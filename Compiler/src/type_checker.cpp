#include <format>
#include <ryo/compiler/core.hpp>
#include <ryo/compiler/primitives.hpp>
#include <ryo/compiler/type_checker.hpp>
#include <ryo/compiler/type_solver.hpp>

#include <llvm/ADT/APInt.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/ADT/StringRef.h>

#include <algorithm>
#include <optional>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace ryo::compiler {
namespace {

constexpr char self_type_name[] = "Self";

struct SpanScope {
    SourceSpan &active;
    SourceSpan previous;
    ~SpanScope() { active = previous; }
};

[[nodiscard]] HIRType unit_type() { return HIRType { HIRType::Kind::Unit, { }, { }, { } }; }

[[nodiscard]] HIRType never_type() { return HIRType { HIRType::Kind::Never, { }, { }, { } }; }

[[nodiscard]] HIRType named_type(std::string name)
{
    HIRType type;
    type.kind = HIRType::Kind::Named;
    type.name = std::move(name);
    return type;
}

[[nodiscard]] std::optional<TypeExpr> type_from_syntax(const Expr &expression)
{
    if (expression.kind == Expr::Kind::TypeConstructor && expression.type_expression.has_value())
        return expression.type_expression;
    if (expression.kind == Expr::Kind::Name) {
        TypeExpr type;
        type.name = expression.value;
        type.arguments = expression.type_arguments;
        type.span = expression.span;
        return type;
    }
    if (expression.kind == Expr::Kind::Unit)
        return TypeExpr { TypeExpr::Kind::Unit, { }, { }, expression.span };
    if (expression.kind == Expr::Kind::Unary && expression.value == "*"
        && expression.children.size() == 1) {
        const auto pointee = type_from_syntax(*expression.children.front());
        if (!pointee.has_value())
            return std::nullopt;
        TypeExpr type;
        type.kind = TypeExpr::Kind::Pointer;
        type.span = expression.span;
        if (pointee->kind == TypeExpr::Kind::Named) {
            type.name = pointee->name;
            type.arguments = pointee->arguments;
        } else {
            type.arguments.push_back(*pointee);
        }
        return type;
    }
    if (expression.kind == Expr::Kind::Index && expression.children.size() == 2) {
        const auto base = type_from_syntax(*expression.children.front());
        const auto argument = type_from_syntax(*expression.children.back());
        if (!base.has_value() || base->kind != TypeExpr::Kind::Named || !argument.has_value())
            return std::nullopt;
        auto type = *base;
        type.arguments.push_back(*argument);
        type.span = expression.span;
        return type;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<llvm::APInt> integer_constant(const Expr &expression)
{
    if (expression.kind == Expr::Kind::Integer) {
        const auto width
            = static_cast<unsigned>(std::max<std::size_t>(64, expression.value.size() * 4 + 2));
        return llvm::APInt(width, llvm::StringRef(expression.value), 10);
    }
    if (expression.kind == Expr::Kind::Unary && (expression.value == "-" || expression.value == "~")
        && expression.children.size() == 1) {
        auto value = integer_constant(*expression.children.front());
        if (value.has_value())
            return expression.value == "-" ? -value->sext(value->getBitWidth() + 1)
                                           : ~value->sext(value->getBitWidth() + 1);
    }
    if (expression.kind == Expr::Kind::Binary && expression.children.size() == 2
        && (expression.value == "+" || expression.value == "-" || expression.value == "*"
            || expression.value == "/" || expression.value == "%" || expression.value == "&"
            || expression.value == "|" || expression.value == "^" || expression.value == "<<"
            || expression.value == ">>")) {
        auto left = integer_constant(*expression.children[0]);
        auto right = integer_constant(*expression.children[1]);
        if (!left.has_value() || !right.has_value())
            return std::nullopt;
        if (expression.value == "<<" || expression.value == ">>") {
            if (right->isNegative())
                return std::nullopt;
            const auto count = right->getLimitedValue(1'000'001);
            if (count > 1'000'000)
                return std::nullopt;
            return expression.value == "<<"
                ? std::optional<llvm::APInt> { left
                          ->sext(left->getBitWidth() + static_cast<unsigned>(count) + 1)
                          .shl(count) }
                : std::optional<llvm::APInt> { left->ashr(count) };
        }
        const auto width = expression.value == "*"
            ? left->getBitWidth() + right->getBitWidth()
            : std::max(left->getBitWidth(), right->getBitWidth()) + 1;
        const auto a = left->sext(width);
        const auto b = right->sext(width);
        if (expression.value == "+")
            return a + b;
        if (expression.value == "-")
            return a - b;
        if (expression.value == "/")
            return b.isZero() ? std::nullopt : std::optional<llvm::APInt> { a.sdiv(b) };
        if (expression.value == "%")
            return b.isZero() ? std::nullopt : std::optional<llvm::APInt> { a.srem(b) };
        if (expression.value == "&")
            return a & b;
        if (expression.value == "|")
            return a | b;
        if (expression.value == "^")
            return a ^ b;
        return a * b;
    }
    return std::nullopt;
}

struct ResumeFlow {
    unsigned normal = 0;
    unsigned breaks = 0;
    unsigned continues = 0;
    unsigned returns = 0;
    bool repeated = false;
};

unsigned advance_resumes(unsigned states, unsigned count)
{
    unsigned result = 0;
    if (states & 4U)
        result |= 4U;
    for (unsigned value = 0; value < 3; ++value)
        if (states & (1U << value)) {
            const auto advanced = std::min(2U, value + count);
            result |= 1U << advanced;
            if (advanced == 2U && value + count >= 2U)
                result |= 4U;
        }
    return result;
}

using ExpressionTypes = std::unordered_map<const Expr *, TypeId>;

unsigned count_resumes(
    const Expr &expression, const ExpressionTypes &types, const HIRTypeTable &table);
ResumeFlow analyze_resumes(const std::vector<StmtPtr> &statements, unsigned initial,
    const ExpressionTypes &types, const HIRTypeTable &table);

unsigned count_resumes(
    const Expr &expression, const ExpressionTypes &types, const HIRTypeTable &table)
{
    unsigned count = expression.kind == Expr::Kind::Resume ? 1U : 0U;
    for (const auto &child : expression.children)
        count = std::min(2U, count + count_resumes(*child, types, table));
    for (const auto &entry : expression.handlers)
        count = std::min(2U, count + count_resumes(*entry, types, table));
    if (count > 2U)
        count = 2U;
    if (!expression.body.empty()) {
        const auto flow = analyze_resumes(expression.body, 1U, types, table);
        if (flow.repeated)
            count = 2U;
        const auto states = flow.normal | flow.returns;
        if (states & 4U)
            count = 2;
        else if (states & 2U)
            count = std::min(2U, count + 1U);
    }
    return count;
}

ResumeFlow analyze_statement_resumes(const Stmt &statement, unsigned initial,
    const ExpressionTypes &types, const HIRTypeTable &table)
{
    ResumeFlow result;
    const auto expression_count
        = statement.expression ? count_resumes(*statement.expression, types, table) : 0U;
    const auto after_expression = advance_resumes(initial, expression_count);
    if (after_expression & 4U)
        result.repeated = true;
    if (statement.expression) {
        const auto found = types.find(statement.expression.get());
        if (found != types.end() && table.records[found->second].kind == HIRType::Kind::Never)
            return result;
    }
    if (statement.second_expression) {
        const auto found = types.find(statement.second_expression.get());
        if (found != types.end() && table.records[found->second].kind == HIRType::Kind::Never)
            return result;
    }
    switch (statement.kind) {
    case Stmt::Kind::Local:
    case Stmt::Kind::Assignment:
    case Stmt::Kind::Expression:
        result.normal = advance_resumes(after_expression,
            statement.second_expression ? count_resumes(*statement.second_expression, types, table)
                                        : 0U);
        result.repeated |= (result.normal & 4U) != 0;
        break;
    case Stmt::Kind::Return:
        result.returns = after_expression;
        break;
    case Stmt::Kind::Break:
        result.breaks = initial;
        break;
    case Stmt::Kind::Continue:
        result.continues = initial;
        break;
    case Stmt::Kind::If: {
        const auto yes = analyze_resumes(statement.body, after_expression, types, table);
        const auto no = analyze_resumes(statement.else_body, after_expression, types, table);
        result.normal = yes.normal | no.normal;
        result.breaks = yes.breaks | no.breaks;
        result.continues = yes.continues | no.continues;
        result.returns = yes.returns | no.returns;
        result.repeated |= yes.repeated | no.repeated;
        break;
    }
    case Stmt::Kind::Switch:
        for (const auto &clause : statement.cases) {
            const auto branch = analyze_resumes(clause.body, after_expression, types, table);
            result.normal |= branch.normal;
            result.breaks |= branch.breaks;
            result.continues |= branch.continues;
            result.returns |= branch.returns;
            result.repeated |= branch.repeated;
        }
        break;
    case Stmt::Kind::While: {
        unsigned headers = initial;
        unsigned visited = 0;
        while (const auto pending = headers & ~visited) {
            visited |= pending;
            const auto condition = advance_resumes(pending, expression_count);
            result.normal |= condition;
            const auto body = analyze_resumes(statement.body, condition, types, table);
            result.normal |= body.breaks;
            result.returns |= body.returns;
            result.repeated |= body.repeated;
            headers |= body.normal | body.continues;
        }
        break;
    }
    }
    return result;
}

ResumeFlow analyze_resumes(const std::vector<StmtPtr> &statements, unsigned initial,
    const ExpressionTypes &types, const HIRTypeTable &table)
{
    ResumeFlow result;
    result.normal = initial;
    for (const auto &statement : statements) {
        const auto next = analyze_statement_resumes(*statement, result.normal, types, table);
        result.repeated |= next.repeated;
        result.normal = next.normal;
        result.breaks |= next.breaks;
        result.continues |= next.continues;
        result.returns |= next.returns;
    }
    return result;
}

} // namespace

TypeChecker::TypeChecker(
    const std::vector<SourceFile> &files, ImportBindings imports, bool test_mode)
    : files_(files)
    , imports_(std::move(imports))
    , test_mode_(test_mode)
{
    const auto &core = core_declarations();
    for (const auto &type : core) {
        symbols_.add(&type);
        symbols_.parameters.emplace(&type, std::vector<SymbolId> { });
        types_.emplace(type.name, TypeRef { &type, 0 });
        type_parameter_counts_.emplace(type.name, type.parameters.size());
        const auto *primitive = core_primitive(type);
        if (primitive == nullptr)
            continue;
        if (primitive->layout.scalar_bits.has_value() || primitive->layout.pointer_sized
            || primitive->layout.scalar_boolean)
            scalar_types_.insert(&type);
        if (primitive->default_integer)
            default_integer_type_ = &type;
        if (primitive->boolean)
            bool_type_ = &type;
        if (primitive->string)
            string_type_ = &type;
    }
}

TypeCheckResult TypeChecker::check()
{
    collect_declarations();
    bind_type_syntax();
    validate_type_cycles();
    if (!diagnostics_.empty())
        return TypeCheckResult { std::move(diagnostics_), { } };
    validate_declarations();
    if (!diagnostics_.empty())
        return TypeCheckResult { std::move(diagnostics_), { } };
    validate_function_bodies();
    validate_effect_contracts();
    if (!test_mode_ && main_count_ == 0) {
        report(0, "compilation unit must define exactly one `main` function");
    } else if (!test_mode_ && main_count_ > 1) {
        report(main_file_, "compilation unit must define exactly one `main` function");
    }
    if (!diagnostics_.empty())
        return TypeCheckResult { std::move(diagnostics_), { } };
    std::unordered_map<const Expr *, HIRValueCategory> expression_categories;
    for (const auto &[expression, type] : expression_types_) {
        expression_categories.emplace(
            expression, classify_expression_category(*expression, type_table_.records[type]));
    }
    std::unordered_map<const Expr *, std::vector<ResolvedHandlerSelection>> selections;
    for (const auto &[expression, resolved] : handle_selections_) {
        auto &bindings = selections[expression];
        for (const auto &selection : resolved) {
            if (selection.owner == nullptr || selection.declaration == nullptr
                || selection.entry >= expression->handlers.size())
                continue;
            const auto provider
                = expression_types_.find(expression->handlers[selection.entry].get());
            if (provider == expression_types_.end())
                continue;
            ResolvedHandlerSelection binding;
            binding.effect = type_table_.intern(selection.effect);
            binding.entry = selection.entry;
            for (const auto &operation : selection.declaration->operations) {
                const auto handler = handlers_.find(
                    method_key(type_table_.records[provider->second], operation.name));
                if (handler == handlers_.end())
                    continue;
                binding.operations.push_back({ operation.name, handler->second.declaration });
            }
            bindings.push_back(std::move(binding));
        }
    }
    auto typed = make_hir_program(std::move(type_table_), files_, expression_types_,
        integer_constants_, boolean_constants_, expression_categories, expression_type_arguments_,
        resolved_expressions_, resolved_patterns_, resolved_pattern_payloads_, symbols_, checked_type_expressions_,
        effect_calls_, selections, handler_result_types_, type_constraints_, test_mode_);
    return TypeCheckResult { std::move(diagnostics_), std::move(typed) };
}

HIRType TypeChecker::builtin_type(const TypeDecl *declaration, std::string name) const
{
    auto result = named_type(std::move(name));
    result.symbol = symbols_.id(declaration);
    return result;
}

HIRType TypeChecker::resolve_type_syntax(const TypeExpr &syntax, std::size_t file,
    const std::unordered_map<std::string, SymbolId> &parameters) const
{
    HIRType type;
    type.span = syntax.span;
    type.span.file_index = file;
    switch (syntax.kind) {
    case TypeExpr::Kind::Named:
        type.kind = HIRType::Kind::Named;
        break;
    case TypeExpr::Kind::Pointer:
        type.kind = HIRType::Kind::Pointer;
        break;
    case TypeExpr::Kind::Slice:
        type.kind = HIRType::Kind::Slice;
        break;
    case TypeExpr::Kind::Unit:
        type.kind = HIRType::Kind::Unit;
        break;
    }
    type.name = syntax.name;
    if (!syntax.name.empty()) {
        if (const auto parameter = parameters.find(syntax.name); parameter != parameters.end()) {
            type.parameter = parameter->second;
        } else {
            const auto key = symbol_key(syntax.name, file);
            auto found = types_.find(key);
            if (found == types_.end() && syntax.name.find('.') == std::string::npos) {
                const auto core = types_.find(syntax.name);
                if (core != types_.end() && core_primitive(*core->second.declaration) != nullptr)
                    found = core;
            }
            if (found != types_.end()) {
                type.symbol = symbols_.id(found->second.declaration);
                type.name = found->second.declaration->name;
            } else if (const auto effect = effects_.find(key); effect != effects_.end()) {
                type.effect_declaration = symbols_.id(effect->second.declaration);
                type.name = effect->second.declaration->name;
            }
        }
    }
    for (const auto &argument : syntax.arguments)
        type.arguments.push_back(
            type_table_.intern(resolve_type_syntax(argument, file, parameters)));
    return type;
}

HIRType TypeChecker::type_of(const TypeExpr &syntax) const
{
    return type_table_.records[checked_type_expressions_.at(&syntax)];
}

std::vector<TypeId> TypeChecker::types_of(const std::vector<TypeExpr> &syntax) const
{
    std::vector<TypeId> result;
    result.reserve(syntax.size());
    for (const auto &type : syntax)
        result.push_back(type_table_.intern(type_of(type)));
    return result;
}

std::vector<TypeChecker::SemanticParameter> TypeChecker::parameter_types(
    const std::vector<Parameter> &parameters) const
{
    std::vector<SemanticParameter> result;
    result.reserve(parameters.size());
    for (const auto &parameter : parameters)
        result.push_back({ type_of(parameter.type), parameter.variadic });
    return result;
}

TypeChecker::SemanticMethod TypeChecker::method_type(const InterfaceMethod &method) const
{
    return { method.name, parameter_types(method.parameters),
        method.return_type.has_value() ? std::optional<HIRType> { type_of(*method.return_type) }
                                       : std::nullopt };
}

void TypeChecker::bind_type_syntax()
{
    for (std::size_t file = 0; file < files_.size(); ++file) {
        for (const auto &top : files_[file].declarations) {
            std::unordered_map<std::string, SymbolId> parameters;
            const auto &names = std::visit(
                [](const auto &declaration) -> const std::vector<std::string> & {
                    if constexpr (std::is_same_v<std::decay_t<decltype(declaration)>, FuncDecl>)
                        return declaration.type_parameters;
                    else
                        return declaration.parameters;
                },
                top.value);
            const auto *source = std::visit(
                [](const auto &declaration) -> const void * { return &declaration; }, top.value);
            auto &ids = symbols_.parameters[source];
            for (const auto &name : names) {
                const auto id = symbols_.next++;
                parameters.emplace(name, id);
                ids.push_back(id);
            }
            const auto *type_decl = std::get_if<TypeDecl>(&top.value);
            const auto *function_decl = std::get_if<FuncDecl>(&top.value);
            if ((type_decl != nullptr && type_decl->kind == TypeDecl::Kind::Interface)
                || (function_decl != nullptr && function_decl->method_owner.has_value()))
                parameters.emplace(self_type_name, symbols_.next++);
            symbols_.scopes.emplace(source, parameters);
            std::optional<HIRType> owner;
            std::unordered_set<SymbolId> used_type_parameters;
            const auto mark_type_parameter_use = [&](const TypeExpr &syntax) {
                if (function_decl == nullptr
                    || (syntax.kind != TypeExpr::Kind::Named
                        && syntax.kind != TypeExpr::Kind::Pointer))
                    return;
                const auto parameter = parameters.find(syntax.name);
                if (parameter != parameters.end()
                    && std::ranges::find(ids, parameter->second) != ids.end())
                    used_type_parameters.insert(parameter->second);
            };
            const auto mark_type_parameter_uses
                = [&](const TypeExpr &syntax, const auto &self) -> void {
                mark_type_parameter_use(syntax);
                for (const auto &argument : syntax.arguments)
                    self(argument, self);
            };
            const auto bind = [&](const TypeExpr &syntax, const auto &self) -> void {
                mark_type_parameter_use(syntax);
                for (const auto &argument : syntax.arguments)
                    self(argument, self);
                auto type = resolve_type_syntax(syntax, file, parameters);
                if (owner.has_value())
                    type = bind_self(type, *owner);
                checked_type_expressions_.insert_or_assign(
                    &syntax, type_table_.intern(std::move(type)));
            };
            const auto expression
                = [&](const Expr &node, const auto &self, const auto &statement) -> void {
                if (function_decl != nullptr && node.kind == Expr::Kind::Call
                    && node.children.size() == 2 && node.children.front()->kind == Expr::Kind::Name
                    && (node.children.front()->value == "sizeof"
                        || node.children.front()->value == "alignof")) {
                    const auto type = type_from_syntax(*node.children.back());
                    if (type.has_value())
                        mark_type_parameter_uses(*type, mark_type_parameter_uses);
                }
                for (const auto &type : node.type_arguments)
                    bind(type, bind);
                if (node.type_expression.has_value())
                    bind(*node.type_expression, bind);
                for (const auto &child : node.children)
                    self(*child, self, statement);
                for (const auto &handler : node.handlers)
                    self(*handler, self, statement);
                for (const auto &body : node.body)
                    statement(*body, statement, self);
            };
            const auto statement
                = [&](const Stmt &node, const auto &self, const auto &expression) -> void {
                if (node.declared_type.has_value())
                    bind(*node.declared_type, bind);
                if (node.pattern.has_value())
                    bind(node.pattern->enum_type, bind);
                if (node.expression)
                    expression(*node.expression, expression, self);
                if (node.second_expression)
                    expression(*node.second_expression, expression, self);
                for (const auto &body : node.body)
                    self(*body, self, expression);
                for (const auto &body : node.else_body)
                    self(*body, self, expression);
                for (const auto &clause : node.cases) {
                    bind(clause.pattern.enum_type, bind);
                    for (const auto &body : clause.body)
                        self(*body, self, expression);
                }
            };
            const auto method = [&](const InterfaceMethod &method) {
                for (const auto &parameter : method.parameters)
                    bind(parameter.type, bind);
                if (method.return_type.has_value())
                    bind(*method.return_type, bind);
            };
            if (const auto *type = std::get_if<TypeDecl>(&top.value)) {
                for (const auto &constraint : type->parameter_constraints)
                    if (constraint.has_value())
                        bind(*constraint, bind);
                for (const auto &field : type->fields)
                    bind(field.type, bind);
                for (const auto &variant : type->variants)
                    if (variant.payload.has_value())
                        bind(*variant.payload, bind);
                if (type->underlying.has_value())
                    bind(*type->underlying, bind);
                for (const auto &item : type->interface_methods)
                    method(item);
                for (const auto &embedded : type->embedded_interfaces)
                    bind(embedded, bind);
            } else if (const auto *function = std::get_if<FuncDecl>(&top.value)) {
                if (function->method_owner.has_value()) {
                    bind(*function->method_owner, bind);
                    owner = type_of(*function->method_owner);
                }
                if (function->receiver.has_value())
                    bind(function->receiver->type, bind);
                for (const auto &parameter : function->parameters)
                    bind(parameter.type, bind);
                for (const auto &constraint : function->type_parameter_constraints)
                    if (constraint.has_value())
                        bind(*constraint, bind);
                for (std::size_t index = 0;
                    index < function->type_parameter_constraints.size() && index < ids.size();
                    ++index)
                    if (function->type_parameter_constraints[index].has_value())
                        used_type_parameters.insert(ids[index]);
                if (function->return_type.has_value())
                    bind(*function->return_type, bind);
                if (function->uses.has_value())
                    for (const auto &effect : *function->uses)
                        bind(effect, bind);
                for (const auto &body : function->body)
                    statement(*body, statement, expression);
                const std::unordered_set<std::string> unique_parameters(
                    function->type_parameters.begin(), function->type_parameters.end());
                if (unique_parameters.size() == function->type_parameters.size()) {
                    for (std::size_t index = 0; index < function->type_parameters.size(); ++index) {
                        if (used_type_parameters.contains(ids[index]))
                            continue;
                        const auto span = index < function->type_parameter_spans.size()
                            ? function->type_parameter_spans[index]
                            : function->span;
                        report(file,
                            "unused type parameter '" + function->type_parameters[index] + "'",
                            span);
                    }
                }
            } else if (const auto *effect = std::get_if<EffectDecl>(&top.value)) {
                for (const auto &operation : effect->operations)
                    method(operation);
            }
        }
    }
    for (const auto &file : files_) {
        for (const auto &top : file.declarations) {
            const auto *source = std::get_if<TypeDecl>(&top.value);
            if (source == nullptr)
                continue;
            const auto id = type_table_.intern(builtin_type(source, source->name));
            auto &type = type_table_.records[id];
            type.parameters = symbols_.parameters.at(source);
            type.declaration_kind = source->kind;
            for (const auto &constraint : source->parameter_constraints)
                type.parameter_constraints.push_back(constraint.has_value()
                        ? std::optional<TypeId> { checked_type_expressions_.at(&*constraint) }
                        : std::nullopt);
            if (source->underlying.has_value())
                type.underlying = checked_type_expressions_.at(&*source->underlying);
        }
    }
}

HIRValueCategory TypeChecker::classify_expression_category(
    const Expr &expression, const HIRType &type) const
{
    const bool enum_variant = enum_variant_expressions_.contains(&expression);
    const bool is_location = local_value_expressions_.contains(&expression)
        || (expression.kind == Expr::Kind::Selector && !enum_variant)
        || expression.kind == Expr::Kind::Index
        || (expression.kind == Expr::Kind::Unary && expression.value == "*");
    if (is_location)
        return HIRValueCategory::Location;
    if (type.kind == HIRType::Kind::Never)
        return HIRValueCategory::Never;
    return HIRValueCategory::Value;
}

void TypeChecker::report(std::size_t file_index, std::string message, SourceSpan span)
{
    if (span.end_offset <= span.begin_offset)
        span = active_span_;
    diagnostics_.push_back({ file_index, span, std::move(message) });
}

std::string TypeChecker::module_key(std::size_t file_index) const
{
    return file_index < files_.size() ? files_[file_index].module_path : std::string { };
}

std::string TypeChecker::symbol_key(std::string_view name, std::size_t file_index) const
{
    std::string owner = module_key(file_index);
    const auto separator = name.find('.');
    if (separator != std::string_view::npos && file_index < files_.size()) {
        const auto alias = name.substr(0, separator);
        const auto imported = std::find_if(files_[file_index].imports.begin(),
            files_[file_index].imports.end(), [&](const ImportDecl &item) {
                const auto path = item.path;
                const auto default_alias = path.substr(
                    path.find_last_of('/') == std::string::npos ? 0 : path.find_last_of('/') + 1);
                return item.alias.value_or(default_alias) == alias;
            });
        if (imported != files_[file_index].imports.end()) {
            const auto binding = imports_.find(&*imported);
            owner = binding == imports_.end() ? imported->path : binding->second;
            return "@" + owner + "::" + std::string(name.substr(separator + 1));
        }
    }
    return owner.empty() ? std::string(name) : "@" + owner + "::" + std::string(name);
}

std::string TypeChecker::type_declaration_key(const TypeDecl *declaration) const
{
    for (const auto &[key, reference] : types_)
        if (reference.declaration == declaration)
            return key;
    return { };
}

const TypeChecker::TypeRef *TypeChecker::type_ref(const HIRType &type) const
{
    if (type.kind == HIRType::Kind::Pointer && type.name.empty() && type.arguments.size() == 1)
        return type_ref(type_table_.records[type.arguments.front()]);
    if (type.parameter != 0 || type.effect_declaration != 0)
        return nullptr;
    if (type.symbol != 0) {
        for (const auto &[key, reference] : types_) {
            static_cast<void>(key);
            if (symbols_.id(reference.declaration) == type.symbol)
                return &reference;
        }
    }
    const auto key = symbol_key(type.name, current_file_);
    if (const auto found = types_.find(key); found != types_.end())
        return &found->second;
    if (type.name.find('.') == std::string::npos) {
        if (const auto found = types_.find(type.name); found != types_.end()
            && std::ranges::any_of(core_declarations(),
                [&](const TypeDecl &core) { return &core == found->second.declaration; }))
            return &found->second;
    }
    return nullptr;
}

std::string TypeChecker::method_key(const HIRType &receiver, std::string_view name) const
{
    if (receiver.parameter != 0)
        return "parameter:" + std::to_string(receiver.parameter) + "." + std::string(name);
    const auto *reference = type_ref(receiver);
    const auto *declaration = reference == nullptr ? nullptr : reference->declaration;
    auto owner = declaration == nullptr ? symbol_key(receiver_base_name(receiver), current_file_)
                                        : type_declaration_key(declaration);
    return owner + "." + std::string(name);
}

void TypeChecker::collect_declarations()
{
    for (std::size_t file_index = 0; file_index < files_.size(); ++file_index) {
        for (const auto &top : files_[file_index].declarations) {
            if (const auto *type = std::get_if<TypeDecl>(&top.value)) {
                symbols_.add(type);
                const auto key = symbol_key(type->name, file_index);
                if (user_type_names_.contains(key) || user_function_names_.contains(key)
                    || user_effect_names_.contains(key)) {
                    report(file_index, "duplicate top-level declaration `" + type->name + "`");
                } else {
                    types_.insert_or_assign(key, TypeRef { type, file_index });
                    type_parameter_counts_.insert_or_assign(key, type->parameters.size());
                    user_type_names_.insert(key);
                }
                continue;
            }

            if (const auto *effect = std::get_if<EffectDecl>(&top.value)) {
                symbols_.add(effect);
                const auto key = symbol_key(effect->name, file_index);
                if (user_type_names_.contains(key) || user_function_names_.contains(key)
                    || user_effect_names_.contains(key)) {
                    report(file_index, "duplicate top-level declaration `" + effect->name + "`",
                        effect->span);
                } else {
                    effects_.emplace(key, EffectRef { effect, file_index });
                    user_effect_names_.insert(key);
                }
                continue;
            }

            const auto *function = std::get_if<FuncDecl>(&top.value);
            if (function == nullptr)
                continue;
            if (function->receiver.has_value()) {
                const auto receiver_name = function->receiver->type.name;
                if (!receiver_name.empty()) {
                    const auto key = symbol_key(receiver_name, file_index) + "." + function->name;
                    auto &declarations = function->is_handler ? handlers_ : methods_;
                    if (!declarations.emplace(key, FunctionRef { function, file_index }).second) {
                        report(file_index,
                            "duplicate " + std::string(function->is_handler ? "handler" : "method")
                                + " `" + function->name + "`");
                    }
                }
            } else if (function->method_owner.has_value()) {
                const auto key
                    = symbol_key(function->method_owner->name, file_index) + "." + function->name;
                if (!methods_.emplace(key, FunctionRef { function, file_index }).second)
                    report(file_index, "duplicate method `" + function->name + "`", function->span);
            } else {
                if (function->is_handler) {
                    report(file_index, "handler requires a receiver", function->span);
                    continue;
                }
                const auto key = symbol_key(function->name, file_index);
                if (user_function_names_.contains(key) || user_type_names_.contains(key)
                    || user_effect_names_.contains(key)) {
                    report(file_index, "duplicate top-level declaration `" + function->name + "`");
                } else {
                    functions_.emplace(key, FunctionRef { function, file_index });
                    user_function_names_.insert(key);
                }
                if (function->name == "main" && files_[file_index].is_entry_module) {
                    if (main_count_ == 0) {
                        main_file_ = file_index;
                    }
                    ++main_count_;
                }
            }
        }
    }
}

std::string TypeChecker::receiver_base_name(const HIRType &type) const
{
    if (type.kind == HIRType::Kind::Pointer && type.name.empty() && type.arguments.size() == 1)
        return receiver_base_name(type_table_.records[type.arguments.front()]);
    if (type.kind == HIRType::Kind::Pointer || type.kind == HIRType::Kind::Named) {
        return type.name;
    }
    return { };
}

void TypeChecker::validate_declarations()
{
    for (std::size_t file_index = 0; file_index < files_.size(); ++file_index) {
        for (const auto &top : files_[file_index].declarations) {
            if (const auto *type = std::get_if<TypeDecl>(&top.value)) {
                validate_type_decl(*type, file_index);
            } else if (const auto *function = std::get_if<FuncDecl>(&top.value)) {
                validate_func_decl(*function, file_index);
            } else if (const auto *effect = std::get_if<EffectDecl>(&top.value)) {
                validate_effect_decl(*effect, file_index);
            }
        }
    }
}

void TypeChecker::validate_effect_decl(const EffectDecl &effect, std::size_t file_index)
{
    std::unordered_set<std::string> parameters(effect.parameters.begin(), effect.parameters.end());
    if (parameters.size() != effect.parameters.size())
        report(file_index, "duplicate effect type parameter", effect.span);
    std::unordered_set<std::string> operations;
    for (const auto &operation : effect.operations) {
        if (!operations.insert(operation.name).second)
            report(
                file_index, "duplicate effect operation `" + operation.name + "`", operation.span);
        std::unordered_set<std::string> names;
        for (const auto &parameter : operation.parameters) {
            if (!names.insert(parameter.name).second)
                report(file_index, "duplicate effect operation parameter `" + parameter.name + "`",
                    parameter.span);
            validate_type(type_of(parameter.type), file_index, effect.parameters);
        }
        if (operation.return_type.has_value())
            validate_type(type_of(*operation.return_type), file_index, effect.parameters);
    }
}

void TypeChecker::validate_type_cycles()
{
    std::unordered_map<std::string, int> colors;
    std::unordered_set<std::string> reported;
    for (const auto &[name, reference] : types_) {
        static_cast<void>(reference);
        visit_type_declaration(name, colors, reported);
    }

    std::unordered_map<std::string, std::vector<std::string>> graph;
    for (const auto &[name, reference] : types_) {
        const auto &declaration = *reference.declaration;
        if (declaration.kind != TypeDecl::Kind::Interface)
            continue;
        auto &edges = graph[name];
        const auto add_references = [&](const HIRType &type, const auto &self) -> void {
            if (type.kind == HIRType::Kind::Named) {
                const auto target = types_.find(type.symbol == 0
                        ? std::string { }
                        : type_declaration_key(symbols_.type_sources.at(type.symbol)));
                if (target != types_.end()
                    && target->second.declaration->kind == TypeDecl::Kind::Interface) {
                    edges.push_back(target->first);
                }
            }
            for (const auto &argument : type.arguments)
                self(type_table_.records[argument], self);
        };
        for (const auto &constraint : declaration.parameter_constraints) {
            if (constraint.has_value())
                add_references(type_of(*constraint), add_references);
        }
        for (const auto &embedded : declaration.embedded_interfaces) {
            add_references(type_of(embedded), add_references);
        }
    }

    std::unordered_map<std::string, std::size_t> index;
    std::unordered_map<std::string, std::size_t> lowlink;
    std::unordered_set<std::string> on_stack;
    std::vector<std::string> stack;
    std::size_t next_index = 0;
    const auto visit = [&](const std::string &name, const auto &self) -> void {
        index[name] = next_index;
        lowlink[name] = next_index++;
        stack.push_back(name);
        on_stack.insert(name);
        for (const auto &target : graph[name]) {
            if (!index.contains(target)) {
                self(target, self);
                lowlink[name] = std::min(lowlink[name], lowlink[target]);
            } else if (on_stack.contains(target)) {
                lowlink[name] = std::min(lowlink[name], index[target]);
            }
        }
        if (lowlink[name] != index[name])
            return;

        std::vector<std::string> component;
        while (!stack.empty()) {
            auto member = std::move(stack.back());
            stack.pop_back();
            on_stack.erase(member);
            component.push_back(member);
            if (member == name)
                break;
        }
        std::unordered_set<std::string> members(component.begin(), component.end());
        bool cyclic = component.size() > 1;
        bool has_requirement = false;
        bool has_external_constraint = false;
        for (const auto &member : component) {
            const auto &declaration = *types_.at(member).declaration;
            has_requirement = has_requirement || !declaration.interface_methods.empty();
            for (const auto &target : graph[member]) {
                cyclic = cyclic || target == member;
                has_external_constraint = has_external_constraint || !members.contains(target);
            }
        }
        if (cyclic && !has_requirement && !has_external_constraint) {
            const auto &declaration = *types_.at(component.front()).declaration;
            report(types_.at(component.front()).file_index,
                "interface constraint cycle has no method requirements", declaration.span);
        }
    };
    for (const auto &[name, edges] : graph) {
        static_cast<void>(edges);
        if (!index.contains(name))
            visit(name, visit);
    }
}

void TypeChecker::visit_type_declaration(const std::string &name,
    std::unordered_map<std::string, int> &colors, std::unordered_set<std::string> &reported)
{
    auto &color = colors[name];
    if (color == 1) {
        if (reported.insert(name).second) {
            const auto found = types_.find(name);
            report(found == types_.end() ? current_file_ : found->second.file_index,
                "recursive type definition involving `" + name + "`");
        }
        return;
    }
    if (color == 2) {
        return;
    }
    color = 1;
    const auto found = types_.find(name);
    if (found != types_.end()) {
        const auto &declaration = *found->second.declaration;
        const auto visit = [&](const HIRType &type, const auto &self) -> void {
            if (type.kind == HIRType::Kind::Pointer || type.kind == HIRType::Kind::Slice
                || type.kind == HIRType::Kind::Unit) {
                return;
            }
            if (type.kind == HIRType::Kind::Named) {
                const auto target = types_.find(type.symbol == 0
                        ? std::string { }
                        : type_declaration_key(symbols_.type_sources.at(type.symbol)));
                if (target != types_.end()) {
                    visit_type_declaration(target->first, colors, reported);
                }
            }
            for (const auto &argument : type.arguments) {
                self(type_table_.records[argument], self);
            }
        };
        if (declaration.underlying.has_value()) {
            visit(type_of(*declaration.underlying), visit);
        }
        for (const auto &field : declaration.fields) {
            visit(type_of(field.type), visit);
        }
        for (const auto &variant : declaration.variants) {
            if (variant.payload.has_value()) {
                visit(type_of(*variant.payload), visit);
            }
        }
    }
    color = 2;
}

void TypeChecker::validate_type_decl(const TypeDecl &type, std::size_t file_index)
{
    std::unordered_set<std::string> names;
    std::unordered_set<std::string> parameters(type.parameters.begin(), type.parameters.end());
    if (parameters.size() != type.parameters.size()) {
        report(file_index, "duplicate type parameter");
    }
    if (type.parameter_constraints.size() != type.parameters.size())
        report(file_index, "type parameter constraints do not match type parameters", type.span);
    if (type.kind == TypeDecl::Kind::Struct) {
        for (const auto &field : type.fields) {
            if (!names.insert(field.name).second) {
                report(file_index, "duplicate structure field `" + field.name + "`");
            }
            validate_type(type_of(field.type), file_index, type.parameters);
        }
    }
    if (type.kind == TypeDecl::Kind::Enum) {
        for (const auto &variant : type.variants) {
            if (!names.insert(variant.name).second) {
                report(file_index, "duplicate enum variant `" + variant.name + "`");
            }
            if (variant.payload.has_value()) {
                validate_type(type_of(*variant.payload), file_index, type.parameters);
            }
        }
    }
    if (type.underlying.has_value()) {
        validate_type(type_of(*type.underlying), file_index, type.parameters);
    }
    for (const auto &constraint : type.parameter_constraints) {
        if (constraint.has_value()) {
            validate_type(type_of(*constraint), file_index, type.parameters, true);
            validate_interface_constraint(*constraint, file_index);
        }
    }
    if (type.kind == TypeDecl::Kind::Interface) {
        std::unordered_set<std::string> methods;
        auto interface_parameters = type.parameters;
        interface_parameters.push_back(self_type_name);
        for (const auto &method : type.interface_methods) {
            if (!methods.insert(method.name).second)
                report(file_index, "duplicate interface method `" + method.name + "`", method.span);
            for (const auto &parameter : method.parameters)
                validate_type(type_of(parameter.type), file_index, interface_parameters);
            if (method.return_type.has_value())
                validate_type(type_of(*method.return_type), file_index, interface_parameters);
        }
        for (const auto &embedded : type.embedded_interfaces)
            validate_type(type_of(embedded), file_index, type.parameters, true);
    }
}

void TypeChecker::validate_func_decl(const FuncDecl &function, std::size_t file_index)
{
    std::unordered_set<std::string> names;
    const auto generic_parameters = function.type_parameters;
    const std::unordered_set<std::string> unique_type_parameters(
        function.type_parameters.begin(), function.type_parameters.end());
    if (unique_type_parameters.size() != function.type_parameters.size())
        report(file_index, "duplicate function type parameter", function.span);
    if (function.type_parameter_constraints.size() != function.type_parameters.size())
        report(file_index, "function type parameter constraints do not match type parameters",
            function.span);
    if (function.is_handler
        && (!function.type_parameters.empty() || function.return_type.has_value()
            || function.uses.has_value()))
        report(
            file_index, "handler cannot declare type parameters, a result, or uses", function.span);
    if (function.is_handler && function.body.empty())
        report(file_index, "handler body cannot be empty", function.span);
    if (function.method_owner.has_value() && function.external_symbol.has_value())
        report(file_index, "external declarations cannot be methods", function.span);
    if (function.external_symbol.has_value()) {
        if (!function.type_parameters.empty())
            report(
                file_index, "external declarations cannot declare type parameters", function.span);
        if (function.is_handler)
            report(file_index, "external declarations cannot be handlers", function.span);
        if (!function.body.empty())
            report(file_index, "external function cannot have a body", function.span);
        if (function.external_symbol->empty())
            report(file_index, "external symbol cannot be empty", function.span);
    }
    if (function.uses.has_value()) {
        std::unordered_set<std::string> listed;
        for (const auto &effect_syntax : *function.uses) {
            const auto effect = type_of(effect_syntax);
            const auto found = effects_.find(symbol_key(effect_syntax.name, file_index));
            if (effect.kind != HIRType::Kind::Named || found == effects_.end()) {
                report(file_index, "unknown effect `" + effect.name + "`", effect.span);
                continue;
            }
            if (found->second.declaration->is_private
                && module_key(found->second.file_index) != module_key(file_index))
                report(file_index, "private effect cannot be referenced from another module",
                    effect.span);
            if (found->second.declaration->parameters.size() != effect.arguments.size())
                report(file_index, "wrong number of effect type arguments", effect.span);
            if (!listed.insert(type_key(effect)).second)
                report(file_index, "duplicate effect in uses", effect.span);
            for (const auto &argument : effect.arguments)
                validate_type(type_table_.records[argument], file_index, generic_parameters);
        }
    }
    for (std::size_t index = 0; index < function.type_parameter_constraints.size(); ++index) {
        if (function.type_parameter_constraints[index].has_value()) {
            validate_type(type_of(*function.type_parameter_constraints[index]), file_index,
                generic_parameters, true);
            validate_interface_constraint(
                *function.type_parameter_constraints[index], file_index);
        }
    }
    if (function.receiver.has_value()) {
        names.insert(function.receiver->name);
        validate_type(type_of(function.receiver->type), file_index, generic_parameters);
    }
    if (function.method_owner.has_value()) {
        const auto found = types_.find(symbol_key(function.method_owner->name, file_index));
        if (found == types_.end()) {
            report(file_index, "unknown method owner type `" + function.method_owner->name + "`",
                function.method_owner->span);
        } else {
            const auto &owner = *found->second.declaration;
            if (owner.kind == TypeDecl::Kind::Alias)
                report(file_index, "a type alias cannot own methods", function.method_owner->span);
            if (owner.parameters.size() != function.type_parameters.size())
                report(file_index, "method owner type parameters do not match the named type",
                    function.method_owner->span);
            if (representation_has_field(owner, function.name))
                report(file_index, "method name conflicts with a structure field", function.span);
            if (owner.kind == TypeDecl::Kind::Enum
                && std::ranges::any_of(owner.variants,
                    [&](const VariantDecl &variant) { return variant.name == function.name; }))
                report(file_index, "method name conflicts with an enum variant", function.span);
        }
        validate_type(type_of(*function.method_owner), file_index, generic_parameters);
    }
    auto method_parameters = generic_parameters;
    if (function.method_owner.has_value())
        method_parameters.push_back(self_type_name);
    for (const auto &parameter : function.parameters) {
        if (!names.insert(parameter.name).second) {
            report(file_index, "duplicate function parameter `" + parameter.name + "`");
        }
        validate_type(type_of(parameter.type), file_index, method_parameters);
    }
    if (function.return_type.has_value()) {
        validate_type(type_of(*function.return_type), file_index, method_parameters);
    }
    if (function.receiver.has_value()) {
        const auto receiver = type_of(function.receiver->type);
        if (receiver.kind == HIRType::Kind::Unit)
            report(file_index, "method receiver must be a named or pointer type");
        const auto found = types_.find(symbol_key(receiver_base_name(receiver), file_index));
        if (found != types_.end()) {
            if (found->second.declaration->kind == TypeDecl::Kind::Alias) {
                report(file_index, "a type alias cannot be a method receiver");
            }
            if (representation_has_field(*found->second.declaration, function.name)) {
                report(file_index, "method name conflicts with a structure field");
            }
        }
    }
    if (function.name == "main" && !function.method_owner.has_value()
        && files_[file_index].is_entry_module
        && (function.receiver.has_value() || !function.parameters.empty()
            || function.return_type.has_value() || function.uses.has_value())) {
        report(file_index, "entry `main` must have signature `func main()` with no effect clause");
    }
}

void TypeChecker::validate_interface_constraint(
    const TypeExpr &constraint, std::size_t file_index)
{
    const auto type = resolve_alias(type_of(constraint));
    const auto *declaration = declaration_for(type);
    if (declaration != nullptr && declaration->kind != TypeDecl::Kind::Interface)
        report(file_index,
            "type parameter constraint must name an interface, got `" + type.name + "`",
            constraint.span);
}

void TypeChecker::validate_type(const HIRType &type, std::size_t file_index,
    const std::vector<std::string> &parameters, bool constraint_position)
{
    if (type.kind == HIRType::Kind::Unit) {
        return;
    }
    if (type.kind == HIRType::Kind::Never) {
        report(file_index, "`Never` is not a source-level type", type.span);
        return;
    }
    if (type.kind == HIRType::Kind::Slice) {
        if (type.arguments.size() != 1) {
            report(file_index, "slice type requires one element type", type.span);
            return;
        }
        validate_type(type_table_.records[type.arguments.front()], file_index, parameters, false);
        return;
    }
    if (type.kind == HIRType::Kind::Pointer) {
        if (type.name.empty()) {
            if (type.arguments.size() != 1) {
                report(file_index, "pointer type requires one pointee type", type.span);
                return;
            }
            validate_type(
                type_table_.records[type.arguments.front()], file_index, parameters, false);
            return;
        }
        for (const auto &argument : type.arguments)
            validate_type(type_table_.records[argument], file_index, parameters, false);
    }
    if (type.parameter != 0) {
        if (!type.arguments.empty())
            report(file_index, "type parameter cannot take type arguments", type.span);
        return;
    }
    const auto key = type.symbol != 0 ? type_declaration_key(symbols_.type_sources.at(type.symbol))
                                      : symbol_key(type.name, file_index);
    auto declaration = types_.find(key);
    if (declaration == types_.end() && type.name.find('.') == std::string::npos) {
        const auto core = types_.find(type.name);
        if (core != types_.end()
            && std::ranges::any_of(core_declarations(),
                [&](const TypeDecl &candidate) { return &candidate == core->second.declaration; }))
            declaration = core;
    }
    if (declaration == types_.end()) {
        report(file_index, "unknown type `" + type.name + "`", type.span);
        if (type.kind == HIRType::Kind::Pointer)
            return;
    }
    if (declaration != types_.end()
        && declaration->second.declaration->kind == TypeDecl::Kind::Interface
        && !constraint_position) {
        report(
            file_index, "interface name may only be used in a constraint or embedding", type.span);
    }
    if (declaration != types_.end() && declaration->second.declaration->is_private
        && module_key(declaration->second.file_index) != module_key(file_index)) {
        report(file_index, "private type cannot be referenced from another module", type.span);
    }
    if ((type.kind == HIRType::Kind::Named || type.kind == HIRType::Kind::Pointer)
        && !type.arguments.empty()) {
        auto count = type_parameter_counts_.find(key);
        if (count == type_parameter_counts_.end()) {
            report(file_index, "type `" + type.name + "` is not parameterized", type.span);
        } else if (count->second != type.arguments.size()) {
            report(file_index, "wrong number of type arguments for `" + type.name + "`", type.span);
        } else if (const auto type_decl = declaration; type_decl != types_.end()) {
            for (std::size_t constraint_index = 0;
                constraint_index < type_decl->second.declaration->parameter_constraints.size();
                ++constraint_index) {
                const auto &constraint
                    = type_decl->second.declaration->parameter_constraints[constraint_index];
                if (!constraint.has_value() || constraint_index >= type.arguments.size())
                    continue;
                if (type_table_.records[type.arguments[constraint_index]].parameter != 0) {
                    continue;
                }
                auto substituted = type_table_.substitute(type_of(*constraint),
                    symbols_.parameters.at(type_decl->second.declaration), type.arguments);
                std::unordered_set<std::string> active;
                if (!satisfies_interface(type_table_.records[type.arguments[constraint_index]],
                        substituted, active)) {
                    report(file_index,
                        "type argument for `"
                            + type_decl->second.declaration->parameters[constraint_index]
                            + "` does not satisfy its interface constraint",
                        type_table_.records[type.arguments[constraint_index]].span);
                }
            }
        }
    }
    for (const auto &argument : type.arguments) {
        validate_type(type_table_.records[argument], file_index, parameters, constraint_position);
    }
}

[[nodiscard]] const TypeDecl &TypeChecker::representation_decl(const TypeDecl &type) const
{
    std::unordered_set<const TypeDecl *> seen;
    const auto *current = &type;
    while ((current->kind == TypeDecl::Kind::Alias || current->kind == TypeDecl::Kind::NewType)
        && current->underlying.has_value() && current->underlying->kind == TypeExpr::Kind::Named) {
        if (!seen.insert(current).second) {
            break;
        }
        const auto *found = declaration_for(type_of(*current->underlying));
        if (found == nullptr || found == current) {
            break;
        }
        current = found;
    }
    return *current;
}

[[nodiscard]] TypeDecl::Kind TypeChecker::representation_kind(const TypeDecl &type) const
{
    return representation_decl(type).kind;
}

[[nodiscard]] bool TypeChecker::representation_has_field(
    const TypeDecl &type, std::string_view field_name) const
{
    const auto &representation = representation_decl(type);
    return std::any_of(representation.fields.begin(), representation.fields.end(),
        [&](const auto &field) { return field.name == field_name; });
}

void TypeChecker::validate_function_bodies()
{
    const auto visit_functions = [&](bool generic_functions) {
        for (std::size_t file_index = 0; file_index < files_.size(); ++file_index)
            for (const auto &top : files_[file_index].declarations) {
                const auto *function = std::get_if<FuncDecl>(&top.value);
                if (function == nullptr || function->is_handler
                    || function->external_symbol.has_value()
                    || function->type_parameters.empty() != !generic_functions)
                    continue;
                check_function(*function, file_index);
            }
    };

    // A generic call can inherit constraints from the callee body. Revisit
    // templates until those obligations have reached callers, independent of
    // declaration order and recursive generic call structure.
    std::size_t previous_constraints = 0;
    for (;;) {
        visit_functions(true);
        if (!diagnostics_.empty())
            return;
        std::size_t constraint_count = 0;
        for (const auto &[function, constraints] : type_constraints_)
            constraint_count += constraints.size();
        if (constraint_count == previous_constraints)
            break;
        previous_constraints = constraint_count;
    }
    visit_functions(false);
}

void TypeChecker::validate_effect_contracts()
{
    for (std::size_t file_index = 0; file_index < files_.size(); ++file_index) {
        for (const auto &top : files_[file_index].declarations) {
            const auto *function = std::get_if<FuncDecl>(&top.value);
            if (function == nullptr || function->is_handler)
                continue;
            std::unordered_set<std::string> allowed;
            if (function->uses.has_value())
                for (const auto &effect : *function->uses)
                    allowed.insert(type_key(type_of(effect)));
            for (const auto &effect : direct_effects_[function]) {
                if (!allowed.contains(effect))
                    report(file_index,
                        "effect `"
                            + (effect_types_.contains(effect)
                                    ? type_table_.records[effect_types_.at(effect)].name
                                    : effect)
                            + "` exceeds uses bound",
                        function->span);
            }
        }
    }
}

void TypeChecker::check_function(const FuncDecl &function, std::size_t file_index)
{
    current_file_ = file_index;
    current_function_ = &function;
    loop_depth_ = 0;
    scopes_.clear();
    scopes_.emplace_back();
    handler_scopes_.clear();
    if (function.receiver.has_value()) {
        add_local(function.receiver->name, type_of(function.receiver->type));
    }
    for (const auto &parameter : function.parameters) {
        add_local(parameter.name,
            function.method_owner.has_value()
                ? bind_self(type_of(parameter.type), type_of(*function.method_owner))
                : type_of(parameter.type));
    }
    check_block(function.body, false);
    if (function.return_type.has_value() && block_can_fall_through(function.body)) {
        report(current_file_, "function may exit without returning a value");
    }
    scopes_.clear();
    handler_scopes_.clear();
    current_function_ = nullptr;
}

void TypeChecker::check_block(const std::vector<StmtPtr> &statements, bool create_scope)
{
    if (create_scope) {
        scopes_.emplace_back();
    }
    for (const auto &statement : statements) {
        check_statement(*statement);
    }
    if (create_scope) {
        scopes_.pop_back();
    }
}

void TypeChecker::check_statement(const Stmt &statement)
{
    SpanScope span_scope { active_span_, active_span_ };
    active_span_ = statement.span;
    switch (statement.kind) {
    case Stmt::Kind::Local: {
        auto declared = statement.declared_type.has_value()
            ? std::optional<HIRType> { type_of(*statement.declared_type) }
            : std::nullopt;
        if (declared.has_value() && current_function_->method_owner.has_value())
            declared = bind_self(*declared, type_of(*current_function_->method_owner));
        if (declared.has_value() && statement.declared_type.has_value())
            checked_type_expressions_.insert_or_assign(
                &*statement.declared_type, type_table_.intern(*declared));
        if (!statement.expression) {
            if (declared.has_value())
                add_local(statement.name, *declared);
            break;
        }
        const auto actual
            = infer_expression(*statement.expression, declared.has_value() ? &*declared : nullptr);
        if (declared.has_value()) {
            const auto &expected = *declared;
            if (!actual.has_value() || !same_or_deferred_type(*actual, expected)) {
                report(current_file_, "local initializer type does not match");
            }
            add_local(statement.name, expected);
        } else if (actual.has_value()) {
            add_local(statement.name, *actual);
        }
        break;
    }
    case Stmt::Kind::Assignment: {
        const auto left = infer_expression(*statement.expression);
        if (!is_location(*statement.expression)) {
            report(current_file_, "assignment target is not a location");
        }
        const auto right = left.has_value() ? infer_expression(*statement.second_expression, &*left)
                                            : infer_expression(*statement.second_expression);
        if (left.has_value() && right.has_value() && !same_or_deferred_type(*left, *right)) {
            report(current_file_, "assignment types do not match");
        }
        break;
    }
    case Stmt::Kind::Expression:
        infer_expression(*statement.expression);
        break;
    case Stmt::Kind::If:
        if (statement.pattern.has_value()) {
            check_if_case(statement);
        } else {
            check_condition(*statement.expression);
            check_block(statement.body, true);
        }
        check_block(statement.else_body, true);
        break;
    case Stmt::Kind::While:
        check_condition(*statement.expression);
        ++loop_depth_;
        check_block(statement.body, true);
        --loop_depth_;
        break;
    case Stmt::Kind::Switch:
        check_switch(statement);
        break;
    case Stmt::Kind::Break:
    case Stmt::Kind::Continue:
        if (loop_depth_ == 0) {
            report(current_file_, "loop control statement is outside a `while`");
        }
        break;
    case Stmt::Kind::Return:
        check_return(statement);
        break;
    }
}

[[nodiscard]] bool TypeChecker::block_can_fall_through(const std::vector<StmtPtr> &statements) const
{
    bool falls_through = true;
    for (const auto &statement : statements) {
        if (!falls_through) {
            break;
        }
        falls_through = statement_can_fall_through(*statement);
    }
    return falls_through;
}

[[nodiscard]] bool TypeChecker::statement_can_fall_through(const Stmt &statement) const
{
    switch (statement.kind) {
    case Stmt::Kind::Return:
    case Stmt::Kind::Break:
    case Stmt::Kind::Continue:
        return false;
    case Stmt::Kind::If:
        return statement.else_body.empty() || block_can_fall_through(statement.body)
            || block_can_fall_through(statement.else_body);
    case Stmt::Kind::Switch:
        if (statement.cases.empty()) {
            return true;
        }
        for (const auto &clause : statement.cases) {
            if (block_can_fall_through(clause.body)) {
                return true;
            }
        }
        return false;
    case Stmt::Kind::While:
    case Stmt::Kind::Local:
    case Stmt::Kind::Assignment:
    case Stmt::Kind::Expression:
        if (statement.expression != nullptr) {
            const auto found = expression_types_.find(statement.expression.get());
            if (found != expression_types_.end()
                && type_table_.records[found->second].kind == HIRType::Kind::Never) {
                return false;
            }
        }
        if (statement.second_expression != nullptr) {
            const auto found = expression_types_.find(statement.second_expression.get());
            if (found != expression_types_.end()
                && type_table_.records[found->second].kind == HIRType::Kind::Never) {
                return false;
            }
        }
        return true;
    }
    return true;
}

void TypeChecker::add_local(const std::string &name, const HIRType &type)
{
    if (!scopes_.back().emplace(name, type_table_.intern(type)).second) {
        report(current_file_, "duplicate local name `" + name + "`");
    }
}

void TypeChecker::check_condition(const Expr &expression)
{
    const auto type = infer_expression(expression);
    if (type.has_value() && type->kind != HIRType::Kind::Never
        && !boolean_or_deferred_type(*type)) {
        report(current_file_, "condition must have type `bool`");
    }
}

void TypeChecker::check_if_case(const Stmt &statement)
{
    const auto inspected = infer_expression(*statement.expression);
    if (!inspected.has_value())
        return;
    const auto *enum_type = find_enum(*inspected);
    if (enum_type == nullptr) {
        report(current_file_, "if case expression must have an enum type");
        return;
    }

    const auto &pattern = *statement.pattern;
    auto info = check_enum_pattern(pattern, *inspected, *enum_type, "if case");
    if (!info.has_value())
        return;
    scopes_.emplace_back();
    if (info->binding.has_value())
        add_local(*info->binding, *info->payload_type);
    check_block(statement.body, false);
    scopes_.pop_back();
}

std::optional<TypeChecker::EnumPatternInfo> TypeChecker::check_enum_pattern(
    const EnumPattern &pattern, const HIRType &inspected, const TypeDecl &enum_type,
    std::string_view context)
{
    const auto matched_type = type_of(pattern.enum_type);
    const auto *matched_ref = type_ref(matched_type);
    if (matched_ref != nullptr && matched_ref->declaration->is_private
        && module_key(matched_ref->file_index) != module_key(current_file_)) {
        report(current_file_, "private type cannot be referenced from another module",
            matched_type.span);
        return std::nullopt;
    }
    if (is_local_name(pattern.enum_type.name) || find_enum(matched_type) != &enum_type
        || (!matched_type.arguments.empty()
            && !same_type(resolve_alias(matched_type), inspected))) {
        report(current_file_, std::string(context) + " enum type does not match the matched value",
            matched_type.span);
        return std::nullopt;
    }
    const auto *variant = find_variant(enum_type, pattern.variant);
    if (variant == nullptr) {
        report(current_file_,
            "unknown " + std::string(context) + " variant `" + pattern.variant + "`",
            pattern.variant_span);
        return std::nullopt;
    }
    resolved_patterns_.insert_or_assign(&pattern, variant);
    if (variant->payload.has_value() ? (!pattern.binding.has_value() && !pattern.discard)
                                     : (pattern.binding.has_value() || pattern.discard)) {
        report(current_file_,
            variant->payload.has_value()
                ? std::string(context) + " must bind or discard its payload"
                : std::string(context) + " has no payload to bind or discard",
            pattern.span);
        return std::nullopt;
    }
    EnumPatternInfo result { variant, pattern.binding, pattern.discard, std::nullopt };
    if (variant->payload.has_value())
        result.payload_type = substitute_payload(inspected, type_of(*variant->payload));
    if (result.payload_type.has_value())
        resolved_pattern_payloads_[&pattern] = type_table_.intern(*result.payload_type);
    return result;
}

void TypeChecker::check_return(const Stmt &statement)
{
    if (inferring_handler_result_) {
        if (!statement.expression) {
            handler_result_candidates_.push_back(unit_type());
            return;
        }
        if (const auto actual = infer_expression(*statement.expression);
            actual.has_value() && actual->kind != HIRType::Kind::Never)
            handler_result_candidates_.push_back(*actual);
        else if (!actual.has_value())
            handler_result_undetermined_ = true;
        return;
    }
    const auto expected = handler_result_type_.value_or(
        (current_function_->return_type.has_value() ? type_of(*current_function_->return_type)
                                                    : unit_type()));
    const auto bound_expected = current_function_->method_owner.has_value()
        ? bind_self(expected, type_of(*current_function_->method_owner))
        : expected;
    if (!statement.expression) {
        if (!same_or_deferred_type(bound_expected, unit_type())) {
            report(current_file_, "return expression is required");
        }
        return;
    }
    const auto actual = infer_expression(*statement.expression, &bound_expected);
    if (actual.has_value() && actual->kind != HIRType::Kind::Never
        && !same_or_deferred_type(*actual, bound_expected)) {
        report(current_file_, "return type does not match function result");
    }
}

void TypeChecker::check_switch(const Stmt &statement)
{
    const auto inspected = infer_expression(*statement.expression);
    if (!inspected.has_value()) {
        return;
    }
    const auto *enum_type = find_enum(*inspected);
    if (enum_type == nullptr) {
        report(current_file_, "switch expression must have an enum type");
        return;
    }
    std::unordered_set<std::string> seen;
    for (const auto &clause : statement.cases) {
        const auto info = check_enum_pattern(clause.pattern, *inspected, *enum_type, "switch case");
        if (!info.has_value())
            continue;
        if (!seen.insert(info->variant->name).second) {
            report(current_file_, "duplicate switch case `" + info->variant->name + "`");
            continue;
        }
        scopes_.emplace_back();
        if (info->binding.has_value())
            add_local(*info->binding, *info->payload_type);
        check_block(clause.body, false);
        scopes_.pop_back();
    }
    if (seen.size() != enum_type->variants.size()) {
        report(current_file_, "switch must cover every enum variant exactly once");
    }
}

class TypeChecker::ExpressionConstraints {
public:
    explicit ExpressionConstraints(TypeChecker &checker)
        : checker_(checker)
    {
    }

    std::vector<TypeConstraintError> solve(const Expr &expression, const HIRType *expected)
    {
        const auto root = collect(expression);
        if (expected != nullptr)
            solver_.equate(root, from_type(*expected), expression.span.begin_offset);
        std::unordered_set<std::size_t> integers;
        for (const auto *declaration : checker_.scalar_types_) {
            const auto *primitive = core_primitive(*declaration);
            if (primitive != nullptr && primitive->layout.scalar_signed.has_value()
                && !primitive->boolean)
                integers.insert(symbol_id(checker_.builtin_type(declaration, declaration->name)));
        }
        const auto default_integer = symbol_id(checker_.builtin_type(
            checker_.default_integer_type_, checker_.default_integer_type_->name));
        auto solution
            = solver_.solve_constraints(solver_.unify(), integers, default_integer, false);
        std::unordered_set<const Expr *> expanded_fields;
        std::unordered_set<const Expr *> expanded_methods;
        std::unordered_map<const Expr *, std::unordered_set<std::size_t>> expanded;
        std::size_t obligations = fields_.size() + methods_.size();
        for (const auto &[call, entry] : calls_)
            obligations += entry.function->type_parameter_constraints.size();
        for (std::size_t pass = 0; pass < obligations; ++pass) {
            bool added = false;
            for (const auto &[field, base] : fields_) {
                if (expanded_fields.contains(field))
                    continue;
                const auto type = to_type(solution.resolve(base));
                if (!type.has_value())
                    continue;
                expanded_fields.insert(field);
                auto owner = checker_.resolve_alias(*type);
                while (owner.kind == HIRType::Kind::Pointer) {
                    if (owner.name.empty() && owner.arguments.size() == 1)
                        owner = checker_.resolve_alias(
                            checker_.type_table_.records[owner.arguments.front()]);
                    else
                        owner.kind = HIRType::Kind::Named;
                }
                std::optional<TypeTerm> member;
                if (owner.kind == HIRType::Kind::Slice && owner.arguments.size() == 1) {
                    if (field->value == "len")
                        member = from_type(named_type("usize"));
                    if (field->value == "ptr")
                        member = TypeSolver::pointer(
                            from_type(checker_.type_table_.records[owner.arguments.front()]));
                } else if (const auto *structure = checker_.find_structure(owner);
                    structure != nullptr) {
                    const auto found
                        = std::find_if(structure->fields.begin(), structure->fields.end(),
                            [&](const auto &item) { return item.name == field->value; });
                    if (found != structure->fields.end()) {
                        std::unordered_map<SymbolId, TypeTerm> parameters;
                        for (std::size_t index = 0;
                            index < std::min(structure->parameters.size(), owner.arguments.size());
                            ++index)
                            parameters.emplace(checker_.symbols_.parameters.at(structure)[index],
                                from_type(checker_.type_table_.records[owner.arguments[index]]));
                        member = from_type(checker_.type_of(found->type), parameters,
                            checker_.type_decl_file(*structure));
                    }
                }
                if (member.has_value()) {
                    solver_.equate(nodes_.at(field), *member, field->span.begin_offset);
                    added = true;
                }
            }
            for (const auto &[call, method] : methods_) {
                if (expanded_methods.contains(call))
                    continue;
                const auto receiver = to_type(solution.resolve(method.base));
                if (!receiver.has_value())
                    continue;
                expanded_methods.insert(call);
                const auto found
                    = checker_.methods_.find(checker_.method_key(*receiver, method.callee->value));
                if (found == checker_.methods_.end())
                    continue;
                const auto &declaration = *found->second.declaration;
                const auto owner
                    = receiver->kind == HIRType::Kind::Pointer && receiver->name.empty()
                    ? checker_.type_table_.records[receiver->arguments.front()]
                    : *receiver;
                std::unordered_map<SymbolId, TypeTerm> parameters;
                for (std::size_t index = 0;
                    index < std::min(declaration.type_parameters.size(), owner.arguments.size());
                    ++index)
                    parameters.emplace(checker_.symbols_.parameters.at(&declaration)[index],
                        from_type(checker_.type_table_.records[owner.arguments[index]]));
                parameters.insert_or_assign(
                    checker_.symbols_.scopes.at(&declaration).at(self_type_name),
                    from_type(*receiver));
                for (std::size_t index = 0;
                    index < method.actuals.size() && index + 1 < declaration.parameters.size();
                    ++index)
                    solver_.equate(method.actuals[index],
                        from_type(checker_.type_of(declaration.parameters[index + 1].type),
                            parameters, found->second.file_index),
                        call->span.begin_offset);
                apply_function_constraints(
                    declaration, parameters, call->span.begin_offset, found->second.file_index);
                solver_.equate(method.result,
                    declaration.return_type.has_value()
                        ? from_type(checker_.type_of(*declaration.return_type), parameters,
                              found->second.file_index)
                        : TypeSolver::unit(),
                    call->span.begin_offset);
                added = true;
            }
            for (const auto &[call, entry] : calls_) {
                for (std::size_t index = 0;
                    index < entry.function->type_parameter_constraints.size(); ++index) {
                    if (!entry.function->type_parameter_constraints[index].has_value()
                        || expanded[call].contains(index))
                        continue;
                    const auto subject = to_type(solution.resolve(entry.parameters[index]));
                    if (!subject.has_value())
                        continue;
                    expanded[call].insert(index);
                    std::unordered_set<const TypeDecl *> visited;
                    added |= collect_interface_methods(*subject,
                        checker_.type_of(*entry.function->type_parameter_constraints[index]),
                        entry.arguments, call->span.begin_offset, visited);
                }
            }
            if (!added)
                break;
            solution = solver_.solve_constraints(solver_.unify(), integers, default_integer, false);
        }
        solution = solver_.solve_constraints(solver_.unify(), integers, default_integer);
        for (const auto &obligation : solution.constraints) {
            const auto left = to_type(solution.resolve(obligation.left));
            if (!left.has_value())
                continue;
            const auto right = obligation.kind == TypeConstraint::Kind::Equal
                ? to_type(solution.resolve(obligation.right))
                : std::nullopt;
            if (obligation.kind == TypeConstraint::Kind::Equal && !right.has_value())
                continue;
            const auto kind = obligation.kind == TypeConstraint::Kind::Equal
                ? HIRTypeConstraint::Kind::Equal
                : obligation.kind == TypeConstraint::Kind::Integer
                ? HIRTypeConstraint::Kind::Integer
                : obligation.kind == TypeConstraint::Kind::Pointer
                ? HIRTypeConstraint::Kind::Pointer
                : HIRTypeConstraint::Kind::EqualityComparable;
            SourceSpan span { checker_.current_file_, obligation.origin, obligation.origin + 1 };
            checker_.record_type_constraint(kind, *left, right, span);
        }
        for (const auto &[node, term] : nodes_) {
            if (auto type = to_type(solution.resolve(term)); type.has_value())
                checker_.solved_expression_types_.insert_or_assign(
                    node, checker_.type_table_.intern(std::move(*type)));
        }
        for (const auto &[call, entry] : calls_) {
            std::vector<TypeId> arguments;
            for (const auto &parameter : entry.parameters) {
                const auto type = to_type(solution.resolve(parameter));
                if (!type.has_value())
                    break;
                arguments.push_back(checker_.type_table_.intern(*type));
            }
            if (arguments.size() == entry.parameters.size())
                checker_.solved_call_arguments_.insert_or_assign(call, std::move(arguments));
        }
        return solution.errors;
    }

private:
    std::size_t symbol_id(const HIRType &type)
    {
        auto canonical = type;
        checker_.normalize_type_identity(canonical);
        canonical.arguments.clear();
        return checker_.type_table_.intern(std::move(canonical)) + 1;
    }

    TypeTerm from_type(const HIRType &type,
        const std::unordered_map<SymbolId, TypeTerm> &parameters = { },
        std::optional<std::size_t> definition_file = std::nullopt)
    {
        if (type.kind == HIRType::Kind::Named && type.arguments.empty()) {
            if (const auto found = parameters.find(type.parameter); found != parameters.end())
                return found->second;
            if (type.parameter != 0 && checker_.current_function_ != nullptr) {
                const auto &generic_parameters
                    = checker_.symbols_.parameters.at(checker_.current_function_);
                if (std::ranges::find(generic_parameters, type.parameter)
                    != generic_parameters.end())
                    return TypeSolver::parameter(type.parameter);
            }
            if (type.name == self_type_name && !definition_file.has_value()
                && checker_.current_function_ != nullptr
                && checker_.current_function_->method_owner.has_value())
                return from_type(checker_.type_of(*checker_.current_function_->method_owner));
        }
        auto normalized = type;
        if (normalized.parameter == 0 && normalized.symbol == 0
            && (normalized.kind == HIRType::Kind::Named
                || (normalized.kind == HIRType::Kind::Pointer && !normalized.name.empty()))) {
            const auto key = checker_.symbol_key(
                normalized.name, definition_file.value_or(checker_.current_file_));
            if (const auto found = checker_.types_.find(key); found != checker_.types_.end())
                normalized.symbol = checker_.symbols_.id(found->second.declaration);
        }
        normalized = checker_.resolve_alias(normalized);
        if (normalized.kind == HIRType::Kind::Unit)
            return TypeSolver::unit();
        if (normalized.kind == HIRType::Kind::Never)
            return TypeSolver::never();
        if (normalized.kind == HIRType::Kind::Pointer) {
            if (normalized.name.empty() && normalized.arguments.size() == 1)
                return TypeSolver::pointer(
                    from_type(checker_.type_table_.records[normalized.arguments.front()],
                        parameters, definition_file));
            auto pointee = named_type(normalized.name);
            pointee.arguments = normalized.arguments;
            pointee.symbol = normalized.symbol;
            pointee.parameter = normalized.parameter;
            pointee.effect_declaration = normalized.effect_declaration;
            return TypeSolver::pointer(from_type(pointee, parameters, definition_file));
        }
        if (normalized.kind == HIRType::Kind::Slice && normalized.arguments.size() == 1)
            return TypeSolver::slice(
                from_type(checker_.type_table_.records[normalized.arguments.front()], parameters,
                    definition_file));
        std::vector<TypeTerm> arguments;
        arguments.reserve(normalized.arguments.size());
        for (const auto &argument : normalized.arguments)
            arguments.push_back(
                from_type(checker_.type_table_.records[argument], parameters, definition_file));
        return TypeSolver::symbol(symbol_id(normalized), std::move(arguments));
    }

    std::optional<HIRType> to_type(const TypeTerm &term) const
    {
        if (term.kind == TypeTerm::Kind::Variable)
            return std::nullopt;
        if (term.kind == TypeTerm::Kind::Unit)
            return unit_type();
        if (term.kind == TypeTerm::Kind::Never)
            return never_type();
        if (term.kind == TypeTerm::Kind::Parameter && checker_.current_function_ != nullptr) {
            const auto &parameters = checker_.symbols_.parameters.at(checker_.current_function_);
            const auto found = std::find(parameters.begin(), parameters.end(), term.symbol);
            if (found != parameters.end()) {
                const auto index = static_cast<std::size_t>(found - parameters.begin());
                auto result = named_type(checker_.current_function_->type_parameters[index]);
                result.parameter = term.symbol;
                return result;
            }
        }
        std::vector<TypeId> arguments;
        for (const auto &argument : term.arguments) {
            auto type = to_type(argument);
            if (!type.has_value())
                return std::nullopt;
            arguments.push_back(checker_.type_table_.intern(std::move(*type)));
        }
        if (term.kind == TypeTerm::Kind::Pointer && arguments.size() == 1)
            return HIRType { HIRType::Kind::Pointer, { }, std::move(arguments), { } };
        if (term.kind == TypeTerm::Kind::Slice && arguments.size() == 1) {
            HIRType slice;
            slice.kind = HIRType::Kind::Slice;
            slice.arguments = std::move(arguments);
            return slice;
        }
        if (term.kind != TypeTerm::Kind::Symbol || term.symbol == 0
            || term.symbol > checker_.type_table_.records.size())
            return std::nullopt;
        auto result = checker_.type_table_.records[term.symbol - 1];
        result.arguments = std::move(arguments);
        return result;
    }

    TypeTerm collect(const Expr &expression)
    {
        if (const auto found = nodes_.find(&expression); found != nodes_.end())
            return found->second;
        const auto result = solver_.variable();
        nodes_.emplace(&expression, result);
        const auto equal = [&](TypeTerm term) {
            solver_.equate(result, std::move(term), expression.span.begin_offset);
        };
        switch (expression.kind) {
        case Expr::Kind::Integer:
            solver_.require_integer(result, expression.span.begin_offset);
            break;
        case Expr::Kind::Null:
            solver_.require_pointer(result, expression.span.begin_offset);
            break;
        case Expr::Kind::String:
            equal(from_type(
                checker_.builtin_type(checker_.string_type_, checker_.string_type_->name)));
            break;
        case Expr::Kind::Boolean:
            equal(from_type(checker_.builtin_type(checker_.bool_type_, checker_.bool_type_->name)));
            break;
        case Expr::Kind::Unit:
            equal(TypeSolver::unit());
            break;
        case Expr::Kind::TypeConstructor:
            if (expression.type_expression.has_value())
                equal(from_type(checker_.type_of(*expression.type_expression)));
            break;
        case Expr::Kind::Name:
            for (auto scope = checker_.scopes_.rbegin(); scope != checker_.scopes_.rend();
                ++scope) {
                if (const auto found = scope->find(expression.value); found != scope->end()) {
                    equal(from_type(checker_.type_table_.records[found->second]));
                    break;
                }
            }
            break;
        case Expr::Kind::Unary: {
            const auto child = collect(*expression.children.front());
            if (expression.value == "-" || expression.value == "~") {
                equal(child);
                solver_.require_integer(result, expression.span.begin_offset);
            } else if (expression.value == "!") {
                const auto boolean = from_type(
                    checker_.builtin_type(checker_.bool_type_, checker_.bool_type_->name));
                equal(boolean);
                solver_.equate(child, boolean, expression.span.begin_offset);
            } else if (expression.value == "&") {
                equal(TypeSolver::pointer(child));
            } else if (expression.value == "*") {
                solver_.equate(child, TypeSolver::pointer(result), expression.span.begin_offset);
            }
            break;
        }
        case Expr::Kind::Binary: {
            const auto left = collect(*expression.children[0]);
            const auto right = collect(*expression.children[1]);
            if (expression.value == "&&" || expression.value == "||") {
                const auto boolean = from_type(
                    checker_.builtin_type(checker_.bool_type_, checker_.bool_type_->name));
                equal(boolean);
                solver_.equate(left, boolean, expression.span.begin_offset);
                solver_.equate(right, boolean, expression.span.begin_offset);
            } else if (expression.value == "==" || expression.value == "!="
                || expression.value == "<" || expression.value == "<=" || expression.value == ">"
                || expression.value == ">=") {
                equal(from_type(
                    checker_.builtin_type(checker_.bool_type_, checker_.bool_type_->name)));
                solver_.equate(left, right, expression.span.begin_offset);
                if (expression.value == "==" || expression.value == "!=")
                    solver_.require_equality_comparable(left, expression.span.begin_offset);
                if (expression.value != "==" && expression.value != "!=")
                    solver_.require_integer(left, expression.span.begin_offset);
            } else if (expression.value == "<<" || expression.value == ">>") {
                equal(left);
                solver_.require_integer(left, expression.span.begin_offset);
                solver_.require_integer(right, expression.span.begin_offset);
            } else {
                equal(left);
                solver_.equate(left, right, expression.span.begin_offset);
                solver_.require_integer(left, expression.span.begin_offset);
            }
            break;
        }
        case Expr::Kind::Index: {
            const auto base = collect(*expression.children.front());
            collect(*expression.children.back());
            solver_.equate(base, TypeSolver::slice(result), expression.span.begin_offset);
            break;
        }
        case Expr::Kind::Handle:
            for (const auto &handler : expression.handlers)
                collect(*handler);
            if (!expression.children.empty())
                equal(collect(*expression.children.front()));
            break;
        case Expr::Kind::Resume:
            if (checker_.handler_result_type_.has_value())
                equal(from_type(*checker_.handler_result_type_));
            for (const auto &child : expression.children)
                collect(*child);
            break;
        case Expr::Kind::StructLiteral: {
            const auto found = checker_.types_.find(
                checker_.symbol_key(expression.value, checker_.current_file_));
            if (found == checker_.types_.end())
                break;
            const auto &declaration = *found->second.declaration;
            equal(from_type(checker_.builtin_type(&declaration, declaration.name)));
            const auto &fields = checker_.representation_decl(declaration).fields;
            for (std::size_t index = 0; index < expression.children.size(); ++index) {
                const auto child = collect(*expression.children[index]);
                if (index >= expression.names.size())
                    continue;
                const auto field = std::find_if(fields.begin(), fields.end(),
                    [&](const auto &item) { return item.name == expression.names[index]; });
                if (field != fields.end())
                    solver_.equate(child,
                        from_type(checker_.type_of(field->type), { },
                            checker_.type_decl_file(declaration)),
                        expression.span.begin_offset);
            }
            break;
        }
        case Expr::Kind::Selector:
            collect_selector(expression, result);
            break;
        case Expr::Kind::Call:
            collect_call(expression, result);
            break;
        }
        return result;
    }

    void collect_selector(const Expr &expression, const TypeTerm &result)
    {
        if (expression.children.empty())
            return;
        const auto &base = *expression.children.front();
        std::string enum_name;
        const std::vector<TypeExpr> *arguments = nullptr;
        if (base.kind == Expr::Kind::Name && !checker_.is_local_name(base.value)) {
            enum_name = base.value;
            arguments = &base.type_arguments;
        } else if (base.kind == Expr::Kind::Selector && base.children.size() == 1
            && base.children.front()->kind == Expr::Kind::Name
            && !checker_.is_local_name(base.children.front()->value)) {
            enum_name = base.children.front()->value + "." + base.value;
            arguments = &base.type_arguments;
        }
        if (!enum_name.empty()) {
            const auto found
                = checker_.types_.find(checker_.symbol_key(enum_name, checker_.current_file_));
            if (found != checker_.types_.end()) {
                const auto &declaration = *found->second.declaration;
                if (declaration.kind == TypeDecl::Kind::Enum
                    && checker_.find_variant(declaration, expression.value) != nullptr) {
                    std::vector<TypeTerm> types;
                    types.reserve(declaration.parameters.size());
                    for (std::size_t index = 0; index < declaration.parameters.size(); ++index)
                        types.push_back(index < arguments->size()
                                ? from_type(checker_.type_of((*arguments)[index]))
                                : solver_.variable());
                    solver_.equate(result,
                        TypeSolver::symbol(
                            symbol_id(checker_.builtin_type(&declaration, declaration.name)),
                            std::move(types)),
                        expression.span.begin_offset);
                    return;
                }
            }
        }
        fields_.emplace(&expression, collect(base));
    }

    void collect_call(const Expr &expression, const TypeTerm &result)
    {
        if (expression.children.empty())
            return;
        const auto &callee = *expression.children.front();
        std::vector<TypeTerm> actuals;
        for (std::size_t index = 1; index < expression.children.size(); ++index)
            actuals.push_back(collect(*expression.children[index]));
        if (callee.kind == Expr::Kind::TypeConstructor && callee.type_expression.has_value()) {
            const auto target = checker_.type_of(*callee.type_expression);
            solver_.equate(result, from_type(target), expression.span.begin_offset);
            if (target.kind == HIRType::Kind::Slice && target.arguments.size() == 1
                && actuals.size() == 2) {
                solver_.equate(actuals[0],
                    TypeSolver::pointer(
                        from_type(checker_.type_table_.records[target.arguments.front()])),
                    expression.span.begin_offset);
                solver_.equate(
                    actuals[1], from_type(named_type("usize")), expression.span.begin_offset);
            }
            return;
        }
        if (callee.kind == Expr::Kind::Name && callee.value == "ptr_cast"
            && callee.type_arguments.size() == 1) {
            solver_.equate(result, from_type(checker_.type_of(callee.type_arguments.front())),
                expression.span.begin_offset);
            if (actuals.size() == 1)
                solver_.require_pointer(actuals.front(), expression.span.begin_offset);
            return;
        }
        std::string function_name;
        if (callee.kind == Expr::Kind::Name) {
            function_name = callee.value;
        } else if (callee.kind == Expr::Kind::Selector && callee.children.size() == 1
            && callee.children.front()->kind == Expr::Kind::Name
            && !checker_.is_local_name(callee.children.front()->value)) {
            function_name = callee.children.front()->value + "." + callee.value;
        }
        if (!function_name.empty()) {
            const auto found = checker_.functions_.find(
                checker_.symbol_key(function_name, checker_.current_file_));
            if (found != checker_.functions_.end()) {
                const auto &function = *found->second.declaration;
                std::unordered_map<SymbolId, TypeTerm> parameters;
                std::vector<TypeTerm> variables;
                for (std::size_t index = 0; index < function.type_parameters.size(); ++index) {
                    auto variable = index < callee.type_arguments.size()
                        ? from_type(checker_.type_of(callee.type_arguments[index]))
                        : solver_.variable();
                    parameters.emplace(checker_.symbols_.parameters.at(&function)[index], variable);
                    variables.push_back(std::move(variable));
                }
                calls_.emplace(&expression, Call { &function, variables, parameters });
                for (std::size_t index = 0;
                    index < std::min(actuals.size(), function.parameters.size()); ++index)
                    solver_.equate(actuals[index],
                        from_type(checker_.type_of(function.parameters[index].type), parameters,
                            found->second.file_index),
                        expression.children[index + 1]->span.begin_offset);
                apply_function_constraints(
                    function, parameters, expression.span.begin_offset, found->second.file_index);
                solver_.equate(result,
                    function.return_type.has_value()
                        ? from_type(checker_.type_of(*function.return_type), parameters,
                              found->second.file_index)
                        : TypeSolver::unit(),
                    expression.span.begin_offset);
                return;
            }
        }
        if (callee.kind == Expr::Kind::Name && checker_.is_conversion_name(callee.value)) {
            solver_.equate(
                result, from_type(named_type(callee.value)), expression.span.begin_offset);
            return;
        }
        if (callee.kind == Expr::Kind::Name && callee.value == "panic") {
            solver_.equate(result, TypeSolver::never(), expression.span.begin_offset);
            return;
        }
        if (callee.kind == Expr::Kind::Name && callee.value == "print") {
            solver_.equate(result, TypeSolver::unit(), expression.span.begin_offset);
            return;
        }
        if (callee.kind == Expr::Kind::Name
            && (callee.value == "sizeof" || callee.value == "alignof")) {
            solver_.equate(result, from_type(named_type("usize")), expression.span.begin_offset);
            return;
        }
        if (callee.kind == Expr::Kind::Selector && !callee.children.empty()) {
            const auto &base = *callee.children.front();
            std::string enum_name;
            const std::vector<TypeExpr> *explicit_arguments = nullptr;
            if (base.kind == Expr::Kind::Name && !checker_.is_local_name(base.value)) {
                enum_name = base.value;
                explicit_arguments = &base.type_arguments;
            } else if (base.kind == Expr::Kind::Selector && base.children.size() == 1
                && base.children.front()->kind == Expr::Kind::Name
                && !checker_.is_local_name(base.children.front()->value)) {
                enum_name = base.children.front()->value + "." + base.value;
                explicit_arguments = &base.type_arguments;
            }
            if (!enum_name.empty()) {
                const auto effect = checker_.effects_.find(
                    checker_.symbol_key(enum_name, checker_.current_file_));
                if (effect != checker_.effects_.end()) {
                    const auto &declaration = *effect->second.declaration;
                    const auto operation
                        = std::find_if(declaration.operations.begin(), declaration.operations.end(),
                            [&](const auto &candidate) { return candidate.name == callee.value; });
                    if (operation != declaration.operations.end()) {
                        std::unordered_map<SymbolId, TypeTerm> parameters;
                        for (std::size_t index = 0; index
                            < std::min(declaration.parameters.size(), explicit_arguments->size());
                            ++index)
                            parameters.emplace(checker_.symbols_.parameters.at(&declaration)[index],
                                from_type(checker_.type_of((*explicit_arguments)[index])));
                        for (std::size_t index = 0;
                            index < std::min(actuals.size(), operation->parameters.size()); ++index)
                            solver_.equate(actuals[index],
                                from_type(checker_.type_of(operation->parameters[index].type),
                                    parameters, effect->second.file_index),
                                expression.span.begin_offset);
                        solver_.equate(result,
                            operation->return_type.has_value()
                                ? from_type(checker_.type_of(*operation->return_type), parameters,
                                      effect->second.file_index)
                                : TypeSolver::unit(),
                            expression.span.begin_offset);
                        return;
                    }
                }
            }
            if (!enum_name.empty()) {
                const auto found
                    = checker_.types_.find(checker_.symbol_key(enum_name, checker_.current_file_));
                if (found != checker_.types_.end()
                    && found->second.declaration->kind == TypeDecl::Kind::Enum) {
                    const auto &declaration = *found->second.declaration;
                    const auto *variant = checker_.find_variant(declaration, callee.value);
                    if (variant != nullptr) {
                        std::unordered_map<SymbolId, TypeTerm> parameters;
                        std::vector<TypeTerm> arguments;
                        for (std::size_t index = 0; index < declaration.parameters.size();
                            ++index) {
                            auto term = index < explicit_arguments->size()
                                ? from_type(checker_.type_of((*explicit_arguments)[index]))
                                : solver_.variable();
                            parameters.emplace(
                                checker_.symbols_.parameters.at(&declaration)[index], term);
                            arguments.push_back(std::move(term));
                        }
                        if (variant->payload.has_value() && actuals.size() == 1)
                            solver_.equate(actuals.front(),
                                from_type(checker_.type_of(*variant->payload), parameters,
                                    found->second.file_index),
                                expression.span.begin_offset);
                        solver_.equate(result,
                            TypeSolver::symbol(
                                symbol_id(checker_.builtin_type(&declaration, declaration.name)),
                                std::move(arguments)),
                            expression.span.begin_offset);
                        return;
                    }
                }
                if (found != checker_.types_.end()) {
                    const auto method = checker_.methods_.find(found->first + "." + callee.value);
                    if (method != checker_.methods_.end()) {
                        const auto &declaration = *method->second.declaration;
                        std::unordered_map<SymbolId, TypeTerm> parameters;
                        for (std::size_t index = 0;
                            index < std::min(
                                declaration.type_parameters.size(), explicit_arguments->size());
                            ++index)
                            parameters.emplace(checker_.symbols_.parameters.at(&declaration)[index],
                                from_type(checker_.type_of((*explicit_arguments)[index])));
                        auto owner_type
                            = checker_.builtin_type(found->second.declaration, enum_name);
                        owner_type.arguments = checker_.types_of(*explicit_arguments);
                        parameters.insert_or_assign(
                            checker_.symbols_.scopes.at(&declaration).at(self_type_name),
                            from_type(owner_type));
                        for (std::size_t index = 0;
                            index < std::min(actuals.size(), declaration.parameters.size());
                            ++index)
                            solver_.equate(actuals[index],
                                from_type(checker_.type_of(declaration.parameters[index].type),
                                    parameters, method->second.file_index),
                                expression.span.begin_offset);
                        solver_.equate(result,
                            declaration.return_type.has_value()
                                ? from_type(checker_.type_of(*declaration.return_type), parameters,
                                      method->second.file_index)
                                : TypeSolver::unit(),
                            expression.span.begin_offset);
                        return;
                    }
                }
            }
            methods_.emplace(&expression, MethodCall { &callee, collect(base), actuals, result });
        }
    }

    void apply_function_constraints(const FuncDecl &function,
        const std::unordered_map<SymbolId, TypeTerm> &parameters, std::size_t origin,
        std::size_t definition_file)
    {
        const auto found = checker_.type_constraints_.find(&function);
        if (found == checker_.type_constraints_.end())
            return;
        for (const auto &constraint : found->second) {
            const auto left = from_type(
                checker_.type_table_.records[constraint.left], parameters, definition_file);
            if (constraint.kind == HIRTypeConstraint::Kind::Equal) {
                solver_.equate(left,
                    from_type(checker_.type_table_.records[*constraint.right], parameters,
                        definition_file),
                    origin);
            } else if (constraint.kind == HIRTypeConstraint::Kind::Integer) {
                solver_.require_integer(left, origin);
            } else if (constraint.kind == HIRTypeConstraint::Kind::Pointer) {
                solver_.require_pointer(left, origin);
            } else {
                solver_.require_equality_comparable(left, origin);
            }
        }
    }

    bool collect_interface_methods(const HIRType &subject, const HIRType &constraint,
        const std::unordered_map<SymbolId, TypeTerm> &outer, std::size_t origin,
        std::unordered_set<const TypeDecl *> &visited)
    {
        const auto normalized = checker_.resolve_alias(constraint);
        const auto *interface = checker_.declaration_for(normalized);
        if (interface == nullptr || interface->kind != TypeDecl::Kind::Interface
            || normalized.arguments.size() != interface->parameters.size()
            || !visited.insert(interface).second)
            return false;
        auto parameters = outer;
        parameters.insert_or_assign(
            checker_.symbols_.scopes.at(interface).at(self_type_name), from_type(subject, outer));
        for (std::size_t index = 0; index < interface->parameters.size(); ++index)
            parameters.insert_or_assign(checker_.symbols_.parameters.at(interface)[index],
                from_type(checker_.type_table_.records[normalized.arguments[index]], outer));
        bool added = false;
        for (const auto &method : interface->interface_methods) {
            std::optional<SemanticMethod> candidate;
            if (checker_.current_function_ != nullptr && subject.kind == HIRType::Kind::Named
                && subject.arguments.empty()) {
                const auto &names = checker_.symbols_.parameters.at(checker_.current_function_);
                const auto found = std::find(names.begin(), names.end(), subject.parameter);
                if (found != names.end()) {
                    const auto index = static_cast<std::size_t>(found - names.begin());
                    if (checker_.current_function_->type_parameter_constraints[index].has_value())
                        candidate = checker_.interface_method_for(
                            checker_.type_of(
                                *checker_.current_function_->type_parameter_constraints[index]),
                            subject, method.name);
                }
            }
            if (!candidate.has_value()) {
                const auto actual_subject = checker_.resolve_alias(subject);
                const auto found
                    = checker_.methods_.find(checker_.method_key(actual_subject, method.name));
                if (found == checker_.methods_.end())
                    continue;
                const auto &declaration = *found->second.declaration;
                if (declaration.is_private
                    && checker_.module_key(found->second.file_index)
                        != checker_.module_key(checker_.current_file_))
                    continue;
                candidate = SemanticMethod { };
                candidate->parameters = checker_.parameter_types(declaration.parameters);
                for (auto &parameter : candidate->parameters)
                    parameter.type = checker_.type_table_.substitute(parameter.type,
                        checker_.symbols_.parameters.at(&declaration), actual_subject.arguments);
                if (declaration.return_type.has_value())
                    candidate->return_type = checker_.type_table_.substitute(
                        checker_.type_of(*declaration.return_type),
                        checker_.symbols_.parameters.at(&declaration), actual_subject.arguments);
                for (auto &parameter : candidate->parameters)
                    parameter.type = checker_.bind_self(parameter.type, actual_subject);
                if (candidate->return_type.has_value())
                    candidate->return_type
                        = checker_.bind_self(*candidate->return_type, actual_subject);
            }
            if (candidate->parameters.size() != method.parameters.size())
                continue;
            for (std::size_t index = 0; index < method.parameters.size(); ++index) {
                solver_.equate(
                    from_type(checker_.type_of(method.parameters[index].type), parameters),
                    from_type(candidate->parameters[index].type), origin);
                added = true;
            }
            solver_.equate(
                from_type((method.return_type.has_value() ? checker_.type_of(*method.return_type)
                                                          : unit_type()),
                    parameters),
                from_type(candidate->return_type.value_or(unit_type())), origin);
            added = true;
        }
        for (const auto &embedded : interface->embedded_interfaces)
            added |= collect_interface_methods(
                subject, checker_.type_of(embedded), parameters, origin, visited);
        return added;
    }

    TypeChecker &checker_;
    TypeSolver solver_;
    std::unordered_map<const Expr *, TypeTerm> nodes_;
    std::unordered_map<const Expr *, TypeTerm> fields_;
    struct Call {
        const FuncDecl *function = nullptr;
        std::vector<TypeTerm> parameters;
        std::unordered_map<SymbolId, TypeTerm> arguments;
    };
    std::unordered_map<const Expr *, Call> calls_;
    struct MethodCall {
        const Expr *callee = nullptr;
        TypeTerm base;
        std::vector<TypeTerm> actuals;
        TypeTerm result;
    };
    std::unordered_map<const Expr *, MethodCall> methods_;
};

std::optional<HIRType> TypeChecker::infer_expression(
    const Expr &expression, const HIRType *expected)
{
    const bool root = expression_depth_++ == 0;
    std::vector<TypeConstraintError> constraint_errors;
    const auto previous_diagnostics = diagnostics_.size();
    if (root) {
        solved_expression_types_.clear();
        solved_call_arguments_.clear();
        constraint_errors = ExpressionConstraints { *this }.solve(expression, expected);
    }
    const auto result = check_expression(expression, expected);
    if (root && diagnostics_.size() == previous_diagnostics && !constraint_errors.empty()) {
        const auto &error = constraint_errors.front();
        report(current_file_,
            error.kind == TypeConstraintError::Kind::Conflict ? "conflicting type requirements"
                : error.kind == TypeConstraintError::Kind::NonInteger
                ? "expression requires an integer type"
                : error.kind == TypeConstraintError::Kind::NonEqualityComparable
                ? "slice equality is not supported"
                : error.kind == TypeConstraintError::Kind::UndeterminedEqualityComparable
                ? "equality operand type cannot be inferred"
                : error.kind == TypeConstraintError::Kind::NonPointer
                ? "expression requires a pointer type"
                : "pointer type cannot be inferred",
            { current_file_, error.origin, error.origin + 1 });
    }
    --expression_depth_;
    if (root) {
        solved_expression_types_.clear();
        solved_call_arguments_.clear();
    }
    return result;
}

std::optional<HIRType> TypeChecker::check_expression(
    const Expr &expression, const HIRType *expected)
{
    if (expected == nullptr) {
        const auto found = solved_expression_types_.find(&expression);
        if (found != solved_expression_types_.end())
            expected = &type_table_.records[found->second];
    }
    SpanScope span_scope { active_span_, active_span_ };
    active_span_ = expression.span;
    if (expression.kind == Expr::Kind::Binary && expression.children.size() == 2) {
        const auto left = integer_constant(*expression.children[0]);
        const auto right = integer_constant(*expression.children[1]);
        if (left.has_value() && right.has_value()) {
            const auto width = std::max(left->getBitWidth(), right->getBitWidth());
            const auto a = left->sext(width);
            const auto b = right->sext(width);
            std::optional<bool> value;
            if (expression.value == "==")
                value = a == b;
            else if (expression.value == "!=")
                value = a != b;
            else if (expression.value == "<")
                value = a.slt(b);
            else if (expression.value == "<=")
                value = a.sle(b);
            else if (expression.value == ">")
                value = a.sgt(b);
            else if (expression.value == ">=")
                value = a.sge(b);
            if (value.has_value()) {
                auto type = builtin_type(bool_type_, bool_type_->name);
                expression_types_.insert_or_assign(&expression, type_table_.intern(type));
                boolean_constants_.insert_or_assign(&expression, *value);
                return type;
            }
        }
    }
    if (auto constant = integer_constant(expression); constant.has_value()) {
        const bool generic_expected = expected != nullptr && is_current_type_parameter(*expected);
        auto type = expected != nullptr && (is_integer_type(*expected) || generic_expected)
            ? *expected
            : builtin_type(default_integer_type_, default_integer_type_->name);
        if (!generic_expected) {
            const auto *primitive = core_primitive(*declaration_for(resolve_alias(type)));
            const auto bits
                = primitive->layout.pointer_sized ? 64U : *primitive->layout.scalar_bits;
            const bool valid = *primitive->layout.scalar_signed
                ? constant->isSignedIntN(bits)
                : !constant->isNegative() && constant->isIntN(bits);
            if (!valid)
                report(current_file_, "integer constant is out of range for `" + type.name + "`",
                    expression.span);
        }
        expression_types_.insert_or_assign(&expression, type_table_.intern(type));
        integer_constants_.insert_or_assign(&expression, llvm::toString(*constant, 10, true));
        return type;
    }
    std::optional<HIRType> result;
    switch (expression.kind) {
    case Expr::Kind::Integer:
        break;
    case Expr::Kind::String:
        result = builtin_type(string_type_, string_type_->name);
        break;
    case Expr::Kind::Boolean:
        result = builtin_type(bool_type_, bool_type_->name);
        break;
    case Expr::Kind::Null:
        if (expected != nullptr) {
            auto resolved = resolve_alias(*expected);
            if (resolved.kind == HIRType::Kind::Pointer || is_current_type_parameter(*expected)) {
                result = *expected;
            }
        }
        if (!result.has_value()) {
            report(current_file_, "`nil` requires an expected pointer type", expression.span);
        }
        break;
    case Expr::Kind::Unit:
        result = unit_type();
        break;
    case Expr::Kind::Name:
        result = infer_name(expression.value);
        break;
    case Expr::Kind::TypeConstructor:
        report(current_file_, "type constructor must be called", expression.span);
        break;
    case Expr::Kind::Selector:
        result = infer_selector(expression, expected);
        break;
    case Expr::Kind::Index:
        result = infer_index(expression);
        break;
    case Expr::Kind::StructLiteral:
        result = infer_struct_literal(expression);
        break;
    case Expr::Kind::Unary:
        result = infer_unary(expression);
        break;
    case Expr::Kind::Binary:
        result = infer_binary(expression);
        break;
    case Expr::Kind::Call:
        result = infer_call(expression, expected);
        break;
    case Expr::Kind::Handle:
        result = infer_handle(expression, expected);
        break;
    case Expr::Kind::Resume:
        result = infer_resume(expression);
        break;
    }
    if (result.has_value()) {
        const bool logical = expression.kind == Expr::Kind::Binary
            && (expression.value == "&&" || expression.value == "||")
            && expression.children.size() == 2;
        bool has_never_child = false;
        for (std::size_t index = 0; index < expression.children.size(); ++index) {
            const auto found = expression_types_.find(expression.children[index].get());
            if (found != expression_types_.end()
                && type_table_.records[found->second].kind == HIRType::Kind::Never
                && (!logical || index == 0)) {
                has_never_child = true;
                break;
            }
        }
        if (has_never_child && expression.kind != Expr::Kind::Handle) {
            result = never_type();
        }
    }
    if (result.has_value()) {
        if (current_function_ != nullptr && current_function_->method_owner.has_value())
            result = bind_self(*result, type_of(*current_function_->method_owner));
        normalize_type_identity(*result);
        if (expression.kind == Expr::Kind::Name && is_local_name(expression.value))
            local_value_expressions_.insert(&expression);
        expression_types_.insert_or_assign(&expression, type_table_.intern(*result));
    }
    return result;
}

std::optional<HIRType> TypeChecker::infer_handle(const Expr &expression, const HIRType *expected)
{
    const auto check_body = [&](const std::vector<StmtPtr> &body) {
        const auto previous_depth = std::exchange(expression_depth_, 0);
        auto previous_types = std::move(solved_expression_types_);
        auto previous_calls = std::move(solved_call_arguments_);
        check_block(body, false);
        expression_depth_ = previous_depth;
        solved_expression_types_ = std::move(previous_types);
        solved_call_arguments_ = std::move(previous_calls);
    };
    HandlerScope scope;
    scope.expression = &expression;
    for (const auto &entry : expression.handlers) {
        const auto type = infer_expression(*entry);
        if (type.has_value())
            scope.entries.push_back({ entry.get(), *type });
    }
    handler_scopes_.push_back(std::move(scope));

    std::optional<HIRType> result;
    if (!expression.children.empty()) {
        const auto body_result = infer_expression(*expression.children.front(), expected);
        if (expected != nullptr) {
            result = *expected;
            if (body_result.has_value() && body_result->kind != HIRType::Kind::Never
                && !same_or_deferred_type(*body_result, *expected))
                report(current_file_, "with body result does not match expected result type",
                    expression.children.front()->span);
        } else {
            if (body_result.has_value() && body_result->kind != HIRType::Kind::Never)
                result = body_result;
        }
    } else {
        scopes_.emplace_back();
        check_body(expression.body);
        const bool body_completes = block_can_fall_through(expression.body);
        std::optional<HIRType> body_result;
        if (body_completes) {
            body_result = unit_type();
            if (!expression.body.empty()
                && expression.body.back()->kind == Stmt::Kind::Expression) {
                const auto found = expression_types_.find(expression.body.back()->expression.get());
                if (found != expression_types_.end())
                    body_result = type_table_.records[found->second];
            }
        }
        if (expected != nullptr) {
            result = *expected;
            if (body_result.has_value() && body_result->kind != HIRType::Kind::Never
                && !same_or_deferred_type(*body_result, *expected))
                report(current_file_, "with body result does not match expected result type",
                    expression.span);
        } else {
            if (body_result.has_value() && body_result->kind != HIRType::Kind::Never)
                result = *body_result;
        }
        scopes_.pop_back();
    }

    if (!result.has_value() && expected == nullptr) {
        auto &selections = handle_selections_[&expression];
        std::vector<HIRType> candidates;
        bool undetermined = false;
        for (const auto &selected : selections) {
            if (selected.entry >= handler_scopes_.back().entries.size())
                continue;
            const auto &provider = handler_scopes_.back().entries[selected.entry].type;
            for (const auto &operation : selected.declaration->operations) {
                const auto found = handlers_.find(method_key(provider, operation.name));
                if (found == handlers_.end() || found->second.declaration->body.empty())
                    continue;
                const auto &handler = *found->second.declaration;
                auto saved_scopes = std::move(scopes_);
                const auto saved_file = current_file_;
                const auto *saved_function = current_function_;
                const auto saved_result = handler_result_type_;
                const auto saved_argument = resume_argument_type_;
                const auto saved_inference = inferring_handler_result_;
                const auto saved_undetermined = handler_result_undetermined_;
                auto saved_candidates = std::move(handler_result_candidates_);
                const auto saved_loop_depth = loop_depth_;
                const auto saved_diagnostics = diagnostics_.size();
                const auto saved_depth = expression_depth_;
                auto previous_types = std::move(solved_expression_types_);
                auto previous_calls = std::move(solved_call_arguments_);
                current_file_ = found->second.file_index;
                current_function_ = &handler;
                scopes_.emplace_back();
                if (handler.receiver.has_value())
                    add_local(handler.receiver->name, type_of(handler.receiver->type));
                for (const auto &parameter : handler.parameters)
                    add_local(parameter.name, type_of(parameter.type));
                handler_result_type_.reset();
                resume_argument_type_ = operation.return_type.has_value()
                    ? type_table_.substitute(type_of(*operation.return_type),
                          symbols_.parameters.at(selected.declaration), selected.effect.arguments)
                    : unit_type();
                inferring_handler_result_ = true;
                handler_result_undetermined_ = false;
                handler_result_candidates_.clear();
                loop_depth_ = 0;
                disabled_handlers_.emplace_back(&expression, type_key(selected.effect));
                check_block(handler.body, false);
                if (block_can_fall_through(handler.body)) {
                    if (!handler.body.empty()
                        && handler.body.back()->kind == Stmt::Kind::Expression) {
                        const auto &last = *handler.body.back()->expression;
                        if (const auto type = expression_types_.find(&last);
                            type != expression_types_.end())
                            handler_result_candidates_.push_back(type_table_.records[type->second]);
                        else
                            handler_result_undetermined_ = true;
                    } else {
                        handler_result_candidates_.push_back(unit_type());
                    }
                }
                candidates.insert(candidates.end(), handler_result_candidates_.begin(),
                    handler_result_candidates_.end());
                undetermined |= handler_result_undetermined_;
                disabled_handlers_.pop_back();
                diagnostics_.resize(saved_diagnostics);
                expression_depth_ = saved_depth;
                solved_expression_types_ = std::move(previous_types);
                solved_call_arguments_ = std::move(previous_calls);
                scopes_ = std::move(saved_scopes);
                current_file_ = saved_file;
                current_function_ = saved_function;
                handler_result_type_ = saved_result;
                resume_argument_type_ = saved_argument;
                inferring_handler_result_ = saved_inference;
                handler_result_undetermined_ = saved_undetermined;
                handler_result_candidates_ = std::move(saved_candidates);
                loop_depth_ = saved_loop_depth;
            }
        }
        for (const auto &candidate : candidates) {
            if (candidate.kind == HIRType::Kind::Never)
                continue;
            if (!result.has_value())
                result = candidate;
            else if (!same_or_deferred_type(*result, candidate))
                report(current_file_, "handler results do not determine one with result type",
                    expression.span);
        }
        if (!result.has_value() && undetermined)
            report(current_file_, "cannot infer with result type from handler results",
                expression.span);
        else if (!result.has_value())
            result = never_type();
    }

    if (result.has_value()) {
        auto &selections = handle_selections_[&expression];
        for (std::size_t index = 0; index < selections.size(); ++index) {
            const auto selected = selections[index];
            if (selected.entry >= handler_scopes_.back().entries.size())
                continue;
            const auto &provider = handler_scopes_.back().entries[selected.entry].type;
            for (const auto &operation : selected.declaration->operations) {
                const auto found = handlers_.find(method_key(provider, operation.name));
                if (found == handlers_.end())
                    continue;
                const auto &handler = *found->second.declaration;
                if (handler.body.empty())
                    continue;
                auto saved_scopes = std::move(scopes_);
                const auto saved_file = current_file_;
                const auto *saved_function = current_function_;
                const auto saved_result = handler_result_type_;
                const auto saved_argument = resume_argument_type_;
                const auto saved_loop_depth = loop_depth_;
                current_file_ = found->second.file_index;
                current_function_ = &handler;
                scopes_.emplace_back();
                if (handler.receiver.has_value())
                    add_local(handler.receiver->name, type_of(handler.receiver->type));
                for (const auto &parameter : handler.parameters)
                    add_local(parameter.name, type_of(parameter.type));
                handler_result_type_ = *result;
                const auto checked_result = type_table_.intern(*result);
                if (const auto checked = handler_result_types_.find(&handler);
                    checked != handler_result_types_.end()
                    && !type_table_.equivalent(checked->second, checked_result)) {
                    report(current_file_,
                        "handler is selected with incompatible handling result types (`"
                            + type_table_.display(checked->second) + "` and `"
                            + type_table_.display(checked_result) + "`)",
                        handler.span);
                } else {
                    handler_result_types_.insert_or_assign(&handler, checked_result);
                }
                resume_argument_type_ = operation.return_type.has_value()
                    ? type_table_.substitute(type_of(*operation.return_type),
                          symbols_.parameters.at(selected.declaration), selected.effect.arguments)
                    : unit_type();
                loop_depth_ = 0;
                disabled_handlers_.emplace_back(&expression, type_key(selected.effect));
                check_body(handler.body);
                const auto resume_flow
                    = analyze_resumes(handler.body, 1U, expression_types_, type_table_);
                if (resume_flow.repeated)
                    report(current_file_, "handler may resume a continuation more than once",
                        handler.span);
                if (block_can_fall_through(handler.body)) {
                    auto body_result = unit_type();
                    if (!handler.body.empty()
                        && handler.body.back()->kind == Stmt::Kind::Expression) {
                        const auto body_type
                            = expression_types_.find(handler.body.back()->expression.get());
                        if (body_type != expression_types_.end())
                            body_result = type_table_.records[body_type->second];
                    }
                    if (!same_or_deferred_type(body_result, *result))
                        report(current_file_, "handler result does not match handle result",
                            handler.span);
                }
                disabled_handlers_.pop_back();
                scopes_ = std::move(saved_scopes);
                current_file_ = saved_file;
                current_function_ = saved_function;
                handler_result_type_ = saved_result;
                resume_argument_type_ = saved_argument;
                loop_depth_ = saved_loop_depth;
            }
        }
    }
    handler_scopes_.pop_back();
    return result;
}

std::optional<HIRType> TypeChecker::infer_resume(const Expr &expression)
{
    if (!handler_result_type_.has_value() || !resume_argument_type_.has_value()) {
        if (!inferring_handler_result_)
            report(current_file_, "resume is only valid in a handler", expression.span);
        return std::nullopt;
    }
    const bool requires_argument = resume_argument_type_->kind != HIRType::Kind::Unit;
    if (expression.children.size() != (requires_argument ? 1U : 0U)) {
        report(current_file_,
            requires_argument ? "resume requires an operation result"
                              : "resume for a unit operation takes no argument",
            expression.span);
    }
    if (!expression.children.empty()) {
        const auto actual = infer_expression(*expression.children.front(), &*resume_argument_type_);
        if (actual.has_value() && !same_or_deferred_type(*actual, *resume_argument_type_))
            report(current_file_, "resume argument type does not match operation result",
                expression.children.front()->span);
    }
    return *handler_result_type_;
}

std::optional<HIRType> TypeChecker::infer_name(const std::string &name)
{
    for (auto scope = scopes_.rbegin(); scope != scopes_.rend(); ++scope) {
        const auto found = scope->find(name);
        if (found != scope->end()) {
            return type_table_.records[found->second];
        }
    }
    if (const auto found = values_.find(name); found != values_.end()) {
        const auto type = types_.find(symbol_key(name, current_file_));
        if (type != types_.end() && type->second.declaration == found->second.declaration)
            return builtin_type(found->second.declaration, name);
    }
    report(current_file_, "unknown value `" + name + "`");
    return std::nullopt;
}

bool TypeChecker::is_local_name(const std::string &name) const
{
    return std::ranges::any_of(scopes_, [&](const auto &scope) { return scope.contains(name); });
}

[[nodiscard]] bool TypeChecker::is_location(const Expr &expression) const
{
    return expression.kind == Expr::Kind::Name
        || (expression.kind == Expr::Kind::Selector
            && !enum_variant_expressions_.contains(&expression))
        || expression.kind == Expr::Kind::Index
        || (expression.kind == Expr::Kind::Unary && expression.value == "*");
}

[[nodiscard]] bool TypeChecker::is_conversion_name(const std::string &name) const
{
    const auto *reference = type_ref(named_type(name));
    if (reference == nullptr) {
        return false;
    }
    const auto kind = reference->declaration->kind;
    return kind == TypeDecl::Kind::Alias || kind == TypeDecl::Kind::NewType;
}

[[nodiscard]] const TypeDecl *TypeChecker::declaration_for(const HIRType &type) const
{
    if (type.kind != HIRType::Kind::Named)
        return nullptr;
    if (type.parameter != 0 || type.effect_declaration != 0)
        return nullptr;
    if (type.symbol != 0)
        return symbols_.type_sources.at(type.symbol);
    const auto *reference = type_ref(type);
    return reference == nullptr ? nullptr : reference->declaration;
}

[[nodiscard]] const TypeDecl *TypeChecker::scalar_family(const HIRType &type) const
{
    const auto *declaration = declaration_for(resolve_alias(type));
    if (declaration == nullptr)
        return nullptr;
    return scalar_types_.contains(declaration) ? declaration : nullptr;
}

[[nodiscard]] bool TypeChecker::is_scalar_value(const HIRType &type, const TypeDecl *kind) const
{
    return scalar_family(type) == kind;
}

[[nodiscard]] bool TypeChecker::is_integer_type(const HIRType &type) const
{
    const auto *declaration = declaration_for(resolve_alias(type));
    const auto *primitive = declaration == nullptr ? nullptr : core_primitive(*declaration);
    return primitive != nullptr && primitive->layout.scalar_signed.has_value()
        && !primitive->boolean;
}

[[nodiscard]] bool TypeChecker::method_satisfies(const HIRType &type, const SemanticMethod &method,
    const HIRType &interface_type, std::unordered_set<std::string> &active) const
{
    static_cast<void>(interface_type);
    static_cast<void>(active);
    if (type.kind == HIRType::Kind::Pointer)
        return false;
    SemanticMethod candidate;
    bool found_symbolic = false;
    if (current_function_ != nullptr && type.kind == HIRType::Kind::Named
        && type.arguments.empty()) {
        const auto &parameters = symbols_.parameters.at(current_function_);
        const auto parameter = std::find(parameters.begin(), parameters.end(), type.parameter);
        if (parameter != parameters.end()) {
            const auto index = static_cast<std::size_t>(parameter - parameters.begin());
            if (current_function_->type_parameter_constraints[index].has_value()) {
                const auto bound = interface_method_for(
                    type_of(*current_function_->type_parameter_constraints[index]), type,
                    method.name);
                if (bound.has_value()) {
                    candidate = *bound;
                    found_symbolic = true;
                }
            }
        }
    }
    if (!found_symbolic) {
        const auto actual_type = resolve_alias(type);
        const auto found = methods_.find(method_key(actual_type, method.name));
        if (found == methods_.end())
            return false;
        const auto &declaration = *found->second.declaration;
        if (declaration.is_private
            && module_key(found->second.file_index) != module_key(current_file_))
            return false;
        candidate.parameters = parameter_types(declaration.parameters);
        for (auto &parameter : candidate.parameters)
            parameter.type = type_table_.substitute(
                parameter.type, symbols_.parameters.at(&declaration), actual_type.arguments);
        candidate.return_type = declaration.return_type.has_value()
            ? std::optional<HIRType> { type_table_.substitute(type_of(*declaration.return_type),
                  symbols_.parameters.at(&declaration), actual_type.arguments) }
            : std::nullopt;
        for (auto &parameter : candidate.parameters)
            parameter.type = bind_self(parameter.type, actual_type);
        if (candidate.return_type.has_value())
            candidate.return_type = bind_self(*candidate.return_type, actual_type);
    }
    if (candidate.parameters.size() != method.parameters.size())
        return false;
    for (std::size_t index = 0; index < method.parameters.size(); ++index) {
        if (candidate.parameters[index].variadic != method.parameters[index].variadic
            || !same_type(candidate.parameters[index].type, method.parameters[index].type))
            return false;
    }
    return same_type(
        candidate.return_type.value_or(unit_type()), method.return_type.value_or(unit_type()));
}

[[nodiscard]] std::optional<TypeChecker::SemanticMethod> TypeChecker::interface_method_for(
    const HIRType &constraint, const HIRType &subject, std::string_view name) const
{
    std::unordered_set<const TypeDecl *> visited;
    const auto find
        = [&](const HIRType &instance, const auto &self) -> std::optional<SemanticMethod> {
        const auto resolved = resolve_alias(instance);
        const auto *declaration = declaration_for(resolved);
        if (declaration == nullptr || declaration->kind != TypeDecl::Kind::Interface
            || resolved.arguments.size() != declaration->parameters.size()
            || !visited.insert(declaration).second)
            return std::nullopt;
        for (const auto &method : declaration->interface_methods) {
            if (method.name != name)
                continue;
            SemanticMethod result = method_type(method);
            for (auto &parameter : result.parameters)
                parameter.type = type_table_.substitute(
                    parameter.type, symbols_.parameters.at(declaration), resolved.arguments);
            if (result.return_type.has_value())
                result.return_type = type_table_.substitute(
                    *result.return_type, symbols_.parameters.at(declaration), resolved.arguments);
            for (auto &parameter : result.parameters)
                parameter.type = bind_self(parameter.type, subject);
            if (result.return_type.has_value())
                result.return_type = bind_self(*result.return_type, subject);
            return result;
        }
        for (const auto &embedded : declaration->embedded_interfaces) {
            const auto inherited
                = self(type_table_.substitute(type_of(embedded),
                           symbols_.parameters.at(declaration), resolved.arguments),
                    self);
            if (inherited.has_value())
                return inherited;
        }
        return std::nullopt;
    };
    return find(constraint, find);
}

[[nodiscard]] bool TypeChecker::satisfies_interface(
    const HIRType &type, const HIRType &constraint, std::unordered_set<std::string> &active) const
{
    if (constraint.kind != HIRType::Kind::Named)
        return false;
    const auto *constraint_decl = declaration_for(constraint);
    if (constraint_decl == nullptr || constraint_decl->kind != TypeDecl::Kind::Interface) {
        return false;
    }
    const auto key = type_key(type) + ":" + type_key(constraint);
    if (!active.insert(key).second)
        return true;
    const auto &declaration = *constraint_decl;
    if (constraint.arguments.size() != declaration.parameters.size())
        return false;
    for (std::size_t index = 0; index < declaration.parameters.size(); ++index) {
        const auto &parameter_constraint = declaration.parameter_constraints[index];
        if (parameter_constraint.has_value()) {
            auto substituted = type_table_.substitute(type_of(*parameter_constraint),
                symbols_.parameters.at(&declaration), constraint.arguments);
            if (!satisfies_interface(
                    type_table_.records[constraint.arguments[index]], substituted, active))
                return false;
        }
    }
    for (const auto &method : declaration.interface_methods) {
        SemanticMethod substituted = method_type(method);
        for (auto &parameter : substituted.parameters) {
            parameter.type = type_table_.substitute(
                parameter.type, symbols_.parameters.at(&declaration), constraint.arguments);
        }
        if (substituted.return_type.has_value()) {
            substituted.return_type = type_table_.substitute(*substituted.return_type,
                symbols_.parameters.at(&declaration), constraint.arguments);
        }
        for (auto &parameter : substituted.parameters)
            parameter.type = bind_self(parameter.type, type);
        if (substituted.return_type.has_value())
            substituted.return_type = bind_self(*substituted.return_type, type);
        if (!method_satisfies(type, substituted, constraint, active))
            return false;
    }
    for (const auto &embedded : declaration.embedded_interfaces) {
        auto substituted = type_table_.substitute(
            type_of(embedded), symbols_.parameters.at(&declaration), constraint.arguments);
        if (!satisfies_interface(type, substituted, active))
            return false;
    }
    return true;
}

[[nodiscard]] std::size_t TypeChecker::type_decl_file(const TypeDecl &declaration) const
{
    for (const auto &[name, reference] : types_) {
        static_cast<void>(name);
        if (reference.declaration == &declaration) {
            return reference.file_index;
        }
    }
    return current_file_;
}

std::optional<HIRType> TypeChecker::infer_selector(const Expr &expression, const HIRType *expected)
{
    if (expression.children.size() != 1) {
        report(current_file_, "invalid selector expression");
        return std::nullopt;
    }
    const auto &base = *expression.children.front();
    std::string enum_name;
    std::vector<TypeId> enum_arguments;
    if (base.kind == Expr::Kind::Name && !is_local_name(base.value)) {
        enum_name = base.value;
        enum_arguments = types_of(base.type_arguments);
    } else if (base.kind == Expr::Kind::Selector && base.children.size() == 1
        && base.children.front()->kind == Expr::Kind::Name
        && !is_local_name(base.children.front()->value)) {
        enum_name = base.children.front()->value + "." + base.value;
        enum_arguments = types_of(base.type_arguments);
    }
    if (!enum_name.empty() && types_.contains(symbol_key(enum_name, current_file_))
        && find_enum(named_type_with_arguments(enum_name, enum_arguments)) != nullptr) {
        const auto type_ref = types_.find(symbol_key(enum_name, current_file_));
        if (type_ref != types_.end() && type_ref->second.declaration->is_private
            && module_key(type_ref->second.file_index) != module_key(current_file_)) {
            report(current_file_, "private type cannot be referenced from another module");
            return std::nullopt;
        }
        const auto *enum_type = find_enum(named_type_with_arguments(enum_name, enum_arguments));
        const auto *variant
            = enum_type == nullptr ? nullptr : find_variant(*enum_type, expression.value);
        if (enum_type != nullptr && variant != nullptr) {
            resolved_expressions_[&expression].variant = variant;
            enum_variant_expressions_.insert(&expression);
            if (variant->payload.has_value()) {
                report(current_file_, "variant constructor requires one payload", expression.span);
                return std::nullopt;
            }
            const auto qualified_type
                = resolve_alias(named_type_with_arguments(enum_name, enum_arguments));
            return check_variant_call(
                { enum_type, variant }, qualified_type.arguments, { }, expected);
        }
        report(current_file_, "unknown qualified variant");
        return std::nullopt;
    }
    return infer_field(expression);
}

std::optional<HIRType> TypeChecker::infer_struct_literal(const Expr &expression)
{
    const auto self_owner = expression.value == self_type_name && current_function_ != nullptr
            && current_function_->method_owner.has_value()
        ? std::optional<HIRType> { type_of(*current_function_->method_owner) }
        : std::nullopt;
    const auto type_name = self_owner.has_value() ? self_owner->name : expression.value;
    const auto type_ref = types_.find(symbol_key(type_name, current_file_));
    if (type_ref == types_.end()
        || representation_kind(*type_ref->second.declaration) != TypeDecl::Kind::Struct) {
        report(
            current_file_, "structure type not found: `" + expression.value + "`", expression.span);
        return std::nullopt;
    }
    resolved_expressions_[&expression].type = type_ref->second.declaration;
    const auto &fields = representation_decl(*type_ref->second.declaration).fields;
    if (type_ref->second.declaration->is_private
        && module_key(type_ref->second.file_index) != module_key(current_file_)) {
        report(current_file_, "private type cannot be constructed from another module",
            expression.span);
        return std::nullopt;
    }
    std::unordered_set<std::string> seen;
    if (expression.names.size() != expression.children.size()) {
        report(current_file_, "invalid structure literal", expression.span);
        return std::nullopt;
    }
    auto &resolved_fields = resolved_expressions_[&expression].fields;
    resolved_fields.resize(expression.names.size(), nullptr);
    for (std::size_t index = 0; index < expression.names.size(); ++index) {
        const auto &name = expression.names[index];
        if (!seen.insert(name).second) {
            report(current_file_, "duplicate structure field `" + name + "`", expression.span);
            continue;
        }
        const auto field = std::find_if(
            fields.begin(), fields.end(), [&](const auto &item) { return item.name == name; });
        if (field == fields.end()) {
            report(current_file_, "unknown structure field `" + name + "`", expression.span);
            continue;
        }
        if (field->is_private
            && module_key(type_decl_file(*type_ref->second.declaration))
                != module_key(current_file_)) {
            report(current_file_, "private field cannot be initialized from another module",
                expression.span);
            continue;
        }
        resolved_fields[index] = &*field;
        const auto field_type = self_owner.has_value()
            ? type_table_.substitute(type_of(field->type),
                  symbols_.parameters.at(type_ref->second.declaration), self_owner->arguments)
            : type_of(field->type);
        const auto actual = infer_expression(*expression.children[index], &field_type);
        if (actual.has_value() && !same_or_deferred_type(*actual, field_type)) {
            report(current_file_, "structure field type does not match",
                expression.children[index]->span);
        }
    }
    if (seen.size() != fields.size()) {
        report(current_file_, "structure literal must initialize every field", expression.span);
    }
    auto result = self_owner.value_or(builtin_type(type_ref->second.declaration, type_name));
    result.symbol = symbols_.id(type_ref->second.declaration);
    return result;
}

std::optional<HIRType> TypeChecker::infer_unary(const Expr &expression)
{
    const auto child = infer_expression(*expression.children.front());
    if (!child.has_value()) {
        return std::nullopt;
    }
    if (child->kind == HIRType::Kind::Never) {
        return never_type();
    }
    if (expression.value == "-") {
        if (!integer_or_deferred_type(*child))
            report(current_file_, "unary `-` requires an integer");
        return *child;
    }
    if (expression.value == "~") {
        if (!integer_or_deferred_type(*child))
            report(current_file_, "unary `~` requires an integer");
        return *child;
    }
    if (expression.value == "!") {
        if (!boolean_or_deferred_type(*child)) {
            report(current_file_, "unary `!` requires `bool`");
        }
        return builtin_type(bool_type_, bool_type_->name);
    }
    if (expression.value == "&") {
        const auto &operand = *expression.children.front();
        if ((!is_location(operand) && operand.kind != Expr::Kind::StructLiteral)
            || child->kind == HIRType::Kind::Never) {
            report(current_file_, "address-of requires an addressable location");
            return std::nullopt;
        }
        auto pointer = *child;
        pointer.kind = HIRType::Kind::Pointer;
        if (child->kind != HIRType::Kind::Named) {
            pointer = HIRType { HIRType::Kind::Pointer, { }, { type_table_.intern(*child) },
                expression.span };
        }
        return pointer;
    }
    if (expression.value == "*") {
        if (child->kind != HIRType::Kind::Pointer) {
            report(current_file_, "dereference requires a pointer");
            return std::nullopt;
        }
        if (child->name.empty() && child->arguments.size() == 1)
            return type_table_.records[child->arguments.front()];
        auto result = *child;
        result.kind = HIRType::Kind::Named;
        return result;
    }
    report(current_file_, "unknown unary operator");
    return std::nullopt;
}

std::optional<HIRType> TypeChecker::infer_binary(const Expr &expression)
{
    if (expression.value == "==" || expression.value == "!=") {
        const auto &left_expression = *expression.children[0];
        const auto &right_expression = *expression.children[1];
        if (left_expression.kind == Expr::Kind::Null && right_expression.kind != Expr::Kind::Null) {
            const auto right = infer_expression(right_expression);
            const auto left = right.has_value()
                    && (resolve_alias(*right).kind == HIRType::Kind::Pointer
                        || is_current_type_parameter(*right))
                ? infer_expression(left_expression, &*right)
                : infer_expression(left_expression);
            if (!left.has_value() || !right.has_value())
                return std::nullopt;
            if (!same_or_deferred_type(*left, *right))
                report(current_file_, "equality operands must have the same type");
            return builtin_type(bool_type_, bool_type_->name);
        }
        if (right_expression.kind == Expr::Kind::Null && left_expression.kind != Expr::Kind::Null) {
            const auto left = infer_expression(left_expression);
            const auto right = left.has_value()
                    && (resolve_alias(*left).kind == HIRType::Kind::Pointer
                        || is_current_type_parameter(*left))
                ? infer_expression(right_expression, &*left)
                : infer_expression(right_expression);
            if (!left.has_value() || !right.has_value())
                return std::nullopt;
            if (!same_or_deferred_type(*left, *right))
                report(current_file_, "equality operands must have the same type");
            return builtin_type(bool_type_, bool_type_->name);
        }
    }
    const bool left_constant = integer_constant(*expression.children[0]).has_value();
    const bool right_constant = integer_constant(*expression.children[1]).has_value();
    std::optional<HIRType> left;
    std::optional<HIRType> right;
    if (left_constant && !right_constant) {
        right = infer_expression(*expression.children[1]);
        left = infer_expression(*expression.children[0],
            right.has_value() && integer_or_deferred_type(*right) ? &*right : nullptr);
    } else {
        left = infer_expression(*expression.children[0]);
        right = infer_expression(*expression.children[1],
            left.has_value() && right_constant && integer_or_deferred_type(*left)
                    && expression.value != "<<" && expression.value != ">>"
                ? &*left
                : nullptr);
    }
    if (!left.has_value() || !right.has_value()) {
        return std::nullopt;
    }
    if (expression.value == "&&" || expression.value == "||") {
        if ((left->kind != HIRType::Kind::Never && !boolean_or_deferred_type(*left))
            || (right->kind != HIRType::Kind::Never && !boolean_or_deferred_type(*right))) {
            report(current_file_, "logical operators require `bool` operands");
        }
        return builtin_type(bool_type_, bool_type_->name);
    }
    if (expression.value == "+" || expression.value == "-" || expression.value == "*"
        || expression.value == "/" || expression.value == "%" || expression.value == "&"
        || expression.value == "|" || expression.value == "^") {
        if ((left->kind != HIRType::Kind::Never && !integer_or_deferred_type(*left))
            || (right->kind != HIRType::Kind::Never && !integer_or_deferred_type(*right))
            || !same_or_deferred_type(*left, *right))
            report(current_file_, "arithmetic operands must have the same integer type");
        return *left;
    }
    if (expression.value == "<<" || expression.value == ">>") {
        if ((left->kind != HIRType::Kind::Never && !integer_or_deferred_type(*left))
            || (right->kind != HIRType::Kind::Never && !integer_or_deferred_type(*right)))
            report(current_file_, "shift operands must be integers");
        if (const auto count = integer_constant(*expression.children[1]);
            count.has_value() && count->isNegative())
            report(current_file_, "shift count cannot be negative");
        return *left;
    }
    if (expression.value == "==" || expression.value == "!=") {
        if (!same_or_deferred_type(*left, *right)) {
            report(current_file_, "equality operands must have the same type");
        } else if (left->kind == HIRType::Kind::Slice) {
            report(current_file_, "slice equality is not supported");
        }
        return builtin_type(bool_type_, bool_type_->name);
    }
    if (expression.value == "<" || expression.value == "<=" || expression.value == ">"
        || expression.value == ">=") {
        if ((left->kind != HIRType::Kind::Never && !integer_or_deferred_type(*left))
            || (right->kind != HIRType::Kind::Never && !integer_or_deferred_type(*right))
            || !same_or_deferred_type(*left, *right))
            report(current_file_, "ordering operands must have the same integer type");
        return builtin_type(bool_type_, bool_type_->name);
    }
    report(current_file_, "unknown binary operator");
    return std::nullopt;
}

std::optional<HIRType> TypeChecker::infer_type_constructor_call(
    const Expr &call, const Expr &constructor)
{
    if (!constructor.type_expression.has_value()) {
        report(current_file_, "type constructor has no target type", call.span);
        return std::nullopt;
    }
    auto target = type_of(*constructor.type_expression);
    if (target.kind != HIRType::Kind::Slice || target.arguments.size() != 1) {
        report(current_file_, "unsupported type constructor", call.span);
        return std::nullopt;
    }
    if (call.children.size() != 3) {
        report(current_file_, "slice conversion requires a pointer and a length", call.span);
        for (std::size_t index = 1; index < call.children.size(); ++index)
            infer_expression(*call.children[index]);
        return target;
    }

    HIRType pointer;
    pointer.kind = HIRType::Kind::Pointer;
    const auto &element = type_table_.records[target.arguments.front()];
    if (element.kind == HIRType::Kind::Named) {
        pointer = element;
        pointer.kind = HIRType::Kind::Pointer;
    } else {
        pointer.arguments.push_back(type_table_.intern(element));
    }
    const auto actual_pointer = infer_expression(*call.children[1], &pointer);
    const auto usize = types_.find("usize");
    const auto expected_length = usize == types_.end()
        ? named_type("usize")
        : builtin_type(usize->second.declaration, "usize");
    const auto actual_length = infer_expression(*call.children[2], &expected_length);
    if (actual_pointer.has_value() && !same_or_deferred_type(*actual_pointer, pointer))
        report(current_file_, "slice conversion requires a pointer to its element type",
            call.children[1]->span);
    if (actual_length.has_value() && !same_or_deferred_type(*actual_length, expected_length))
        report(current_file_, "slice conversion length must have type `usize`",
            call.children[2]->span);
    return target;
}

std::optional<HIRType> TypeChecker::infer_call(const Expr &expression, const HIRType *expected)
{
    if (expression.children.empty()) {
        report(current_file_, "invalid call expression");
        return std::nullopt;
    }
    const auto &callee = *expression.children.front();
    std::vector<const Expr *> arguments;
    for (std::size_t index = 1; index < expression.children.size(); ++index) {
        arguments.push_back(expression.children[index].get());
    }

    if (callee.kind == Expr::Kind::TypeConstructor)
        return infer_type_constructor_call(expression, callee);

    if (callee.kind == Expr::Kind::Name
        && (callee.value == "sizeof" || callee.value == "alignof")) {
        if (!callee.type_arguments.empty() || arguments.size() != 1) {
            report(current_file_, "layout query requires one type argument", expression.span);
            return std::nullopt;
        }
        const auto &argument = *arguments.front();
        const auto type_argument = type_from_syntax(argument);
        if (!type_argument.has_value()) {
            report(current_file_, "layout query argument is not a type", argument.span);
            return std::nullopt;
        }
        const auto parameters = current_function_ == nullptr
            ? std::unordered_map<std::string, SymbolId> { }
            : symbols_.scopes.at(current_function_);
        auto resolved = resolve_type_syntax(*type_argument, current_file_, parameters);
        if (current_function_ != nullptr && current_function_->method_owner.has_value())
            resolved = bind_self(resolved, type_of(*current_function_->method_owner));
        validate_type(resolved, current_file_,
            current_function_ == nullptr ? std::vector<std::string> { }
                                         : current_function_->type_parameters);
        expression_type_arguments_[&expression] = { type_table_.intern(resolved) };
        const auto usize = types_.find("usize");
        return usize == types_.end()
            ? std::optional<HIRType> { named_type("usize") }
            : std::optional<HIRType> { builtin_type(usize->second.declaration, "usize") };
    }

    if (callee.kind == Expr::Kind::Name && callee.value == "ptr_cast") {
        if (callee.type_arguments.size() != 1
            || callee.type_arguments.front().kind != TypeExpr::Kind::Pointer) {
            report(current_file_, "`ptr_cast` requires one pointer target type", callee.span);
            for (const auto *argument : arguments)
                infer_expression(*argument);
            return std::nullopt;
        }
        if (arguments.size() != 1) {
            report(current_file_, "`ptr_cast` requires one pointer argument", expression.span);
            for (const auto *argument : arguments)
                infer_expression(*argument);
            return type_of(callee.type_arguments.front());
        }
        const auto source = infer_expression(*arguments.front());
        if (source.has_value() && resolve_alias(*source).kind != HIRType::Kind::Pointer)
            report(
                current_file_, "`ptr_cast` requires a pointer argument", arguments.front()->span);
        return type_of(callee.type_arguments.front());
    }

    if (callee.kind == Expr::Kind::Name) {
        for (auto scope = scopes_.rbegin(); scope != scopes_.rend(); ++scope) {
            if (scope->contains(callee.value)) {
                report(current_file_, "value `" + callee.value + "` is not callable");
                for (const auto *argument : arguments)
                    infer_expression(*argument);
                return std::nullopt;
            }
        }
    }

    // A built-in operation participates only when no source declaration
    // occupies the same name in the source namespace.
    if (callee.kind == Expr::Kind::Name) {
        const auto function = functions_.find(symbol_key(callee.value, current_file_));
        if (function != functions_.end()) {
            if (function->second.declaration->is_private
                && module_key(function->second.file_index) != module_key(current_file_)) {
                report(current_file_, "private function cannot be called from another module");
                return std::nullopt;
            }
            resolved_expressions_[&callee].function = function->second.declaration;
            auto type_arguments
                = infer_function_type_arguments(expression, *function->second.declaration,
                    arguments, types_of(callee.type_arguments), expected);
            if (!type_arguments.has_value())
                return std::nullopt;
            const auto result
                = check_function_call(*function->second.declaration, arguments, *type_arguments);
            if (type_arguments->size() == function->second.declaration->type_parameters.size()) {
                expression_type_arguments_[&expression] = *type_arguments;
            }
            if (function->second.declaration->uses.has_value()
                && type_arguments->size() == function->second.declaration->type_parameters.size()) {
                for (const auto &effect : *function->second.declaration->uses)
                    require_effect(
                        type_table_.substitute(type_of(effect),
                            symbols_.parameters.at(function->second.declaration), *type_arguments),
                        expression.span);
            }
            return result;
        }
    }

    if (callee.kind == Expr::Kind::Name && callee.type_arguments.empty()
        && (callee.value == "panic" || callee.value == "print")) {
        if (callee.value == "panic") {
            if (!check_argument_count(arguments, 0)) {
                for (const auto argument : arguments)
                    infer_expression(*argument);
            }
            return never_type();
        }
        if (!check_argument_count(arguments, 1)) {
            for (const auto argument : arguments)
                infer_expression(*argument);
            return std::nullopt;
        }
        const auto argument = infer_expression(*arguments.front());
        if (!argument.has_value())
            return std::nullopt;
        if (argument->kind == HIRType::Kind::Never)
            return never_type();
        if (callee.value == "print") {
            return unit_type();
        }
        report(current_file_, "unknown built-in function");
        return std::nullopt;
    }

    if (callee.kind == Expr::Kind::Name && is_conversion_name(callee.value)) {
        const auto *type_declaration = type_ref(named_type(callee.value));
        if (type_declaration == nullptr) {
            report(current_file_, "unknown conversion type `" + callee.value + "`", callee.span);
            return std::nullopt;
        }
        resolved_expressions_[&callee].type = type_declaration->declaration;
        auto target = builtin_type(type_declaration->declaration, callee.value);
        if (arguments.size() != 1) {
            report(current_file_, "scalar conversion requires one argument");
        } else {
            const auto actual = infer_expression(*arguments.front(),
                integer_constant(*arguments.front()).has_value() && is_integer_type(target)
                    ? &target
                    : nullptr);
            if (actual.has_value() && actual->kind != HIRType::Kind::Never
                && !(is_integer_type(*actual) && is_integer_type(target))
                && scalar_family(*actual) != scalar_family(target)) {
                report(current_file_, "scalar conversion requires compatible primitive types");
            }
        }
        return target;
    }
    if (callee.kind == Expr::Kind::Selector) {
        const auto &base = *callee.children.front();
        const bool qualified_effect = base.kind == Expr::Kind::Name
            || (base.kind == Expr::Kind::Selector && base.children.size() == 1
                && base.children.front()->kind == Expr::Kind::Name);
        const auto effect_name = base.kind == Expr::Kind::Name ? base.value
            : qualified_effect ? base.children.front()->value + "." + base.value
                               : std::string { };
        if (qualified_effect && !(base.kind == Expr::Kind::Name && is_local_name(base.value))) {
            const auto effect = effects_.find(symbol_key(effect_name, current_file_));
            if (effect != effects_.end()) {
                const auto &declaration = *effect->second.declaration;
                if (declaration.is_private
                    && module_key(effect->second.file_index) != module_key(current_file_))
                    report(current_file_, "private effect cannot be called from another module",
                        expression.span);
                if (base.type_arguments.size() != declaration.parameters.size()) {
                    report(current_file_, "wrong number of effect type arguments", base.span);
                    return std::nullopt;
                }
                const auto operation = std::find_if(declaration.operations.begin(),
                    declaration.operations.end(), [&](const InterfaceMethod &candidate) {
                        return candidate.name == callee.value;
                    });
                if (operation == declaration.operations.end()) {
                    report(current_file_, "unknown effect operation `" + callee.value + "`",
                        callee.span);
                    return std::nullopt;
                }
                auto instantiated = named_type(declaration.name);
                instantiated.arguments = types_of(base.type_arguments);
                instantiated.effect_declaration = symbols_.id(&declaration);
                effect_calls_[&expression] = type_table_.intern(instantiated);
                check_argument_count(arguments, operation->parameters.size());
                for (std::size_t index = 0;
                    index < std::min(arguments.size(), operation->parameters.size()); ++index) {
                    const auto parameter
                        = type_table_.substitute(type_of(operation->parameters[index].type),
                            symbols_.parameters.at(&declaration), types_of(base.type_arguments));
                    const auto actual = infer_expression(*arguments[index], &parameter);
                    if (actual.has_value() && !same_or_deferred_type(*actual, parameter))
                        report(current_file_, "effect operation argument type does not match",
                            arguments[index]->span);
                }
                require_effect(instantiated, expression.span);
                return operation->return_type.has_value()
                    ? type_table_.substitute(type_of(*operation->return_type),
                          symbols_.parameters.at(&declaration), types_of(base.type_arguments))
                    : unit_type();
            }
        }
        std::string enum_name;
        std::vector<TypeId> enum_arguments;
        if (base.kind == Expr::Kind::Name && !is_local_name(base.value)) {
            enum_name = base.value;
            enum_arguments = types_of(base.type_arguments);
        } else if (base.kind == Expr::Kind::Selector && base.children.size() == 1
            && base.children.front()->kind == Expr::Kind::Name
            && !is_local_name(base.children.front()->value)) {
            enum_name = base.children.front()->value + "." + base.value;
            enum_arguments = types_of(base.type_arguments);
        }
        if (!enum_name.empty() && types_.contains(symbol_key(enum_name, current_file_))
            && find_enum(named_type_with_arguments(enum_name, enum_arguments)) != nullptr) {
            const auto type_ref = types_.find(symbol_key(enum_name, current_file_));
            if (type_ref != types_.end() && type_ref->second.declaration->is_private
                && module_key(type_ref->second.file_index) != module_key(current_file_)) {
                report(current_file_, "private type cannot be referenced from another module");
                return std::nullopt;
            }
            const auto type = named_type_with_arguments(enum_name, enum_arguments);
            const auto *enum_type = find_enum(type);
            if (enum_type != nullptr) {
                const auto *variant = find_variant(*enum_type, callee.value);
                if (variant != nullptr) {
                    if (!variant->payload.has_value()) {
                        report(current_file_, "payloadless variant is a value and cannot be called",
                            callee.span);
                        return std::nullopt;
                    }
                    const auto qualified_type
                        = resolve_alias(named_type_with_arguments(enum_name, enum_arguments));
                    resolved_expressions_[&callee].variant = variant;
                    return check_variant_call(
                        { enum_type, variant }, qualified_type.arguments, arguments, expected);
                }
            }
        }
        if (!enum_name.empty()) {
            const auto owner = types_.find(symbol_key(enum_name, current_file_));
            if (owner != types_.end()) {
                if (owner->second.declaration->is_private
                    && module_key(owner->second.file_index) != module_key(current_file_)) {
                    report(current_file_, "private type cannot be referenced from another module",
                        base.span);
                    return std::nullopt;
                }
                auto owner_type = named_type_with_arguments(enum_name, enum_arguments);
                owner_type.span = base.span;
                validate_type(owner_type, current_file_,
                    current_function_ == nullptr ? std::vector<std::string> { }
                                                 : current_function_->type_parameters);
                const auto method = methods_.find(owner->first + "." + callee.value);
                if (method != methods_.end()) {
                    if (method->second.declaration->is_private
                        && module_key(method->second.file_index) != module_key(current_file_)) {
                        report(current_file_, "private method cannot be called from another module",
                            expression.span);
                        return std::nullopt;
                    }
                    resolved_expressions_[&callee].function = method->second.declaration;
                    if (!callee.type_arguments.empty()) {
                        report(
                            current_file_, "methods cannot declare type parameters", callee.span);
                        return std::nullopt;
                    }
                    const auto result = check_function_call(
                        *method->second.declaration, arguments, enum_arguments);
                    expression_type_arguments_[&expression] = enum_arguments;
                    if (method->second.declaration->uses.has_value())
                        for (const auto &effect : *method->second.declaration->uses)
                            require_effect(type_table_.substitute(type_of(effect),
                                               symbols_.parameters.at(method->second.declaration),
                                               enum_arguments),
                                expression.span);
                    return result;
                }
            }
        }
        if (base.kind == Expr::Kind::Name && !is_local_name(base.value)) {
            const auto function
                = functions_.find(symbol_key(base.value + "." + callee.value, current_file_));
            if (function != functions_.end()) {
                if (function->second.declaration->is_private
                    && module_key(function->second.file_index) != module_key(current_file_)) {
                    report(current_file_, "private function cannot be called from another module",
                        expression.span);
                    return std::nullopt;
                }
                resolved_expressions_[&callee].function = function->second.declaration;
                auto type_arguments
                    = infer_function_type_arguments(expression, *function->second.declaration,
                        arguments, types_of(callee.type_arguments), expected);
                if (!type_arguments.has_value())
                    return std::nullopt;
                const auto result = check_function_call(
                    *function->second.declaration, arguments, *type_arguments);
                if (type_arguments->size() == function->second.declaration->type_parameters.size())
                    expression_type_arguments_[&expression] = *type_arguments;
                if (function->second.declaration->uses.has_value()
                    && type_arguments->size()
                        == function->second.declaration->type_parameters.size()) {
                    for (const auto &effect : *function->second.declaration->uses)
                        require_effect(type_table_.substitute(type_of(effect),
                                           symbols_.parameters.at(function->second.declaration),
                                           *type_arguments),
                            expression.span);
                }
                return result;
            }
        }
    }
    if (callee.kind == Expr::Kind::Selector && !callee.children.empty()) {
        const auto receiver = infer_expression(*callee.children.front());
        if (receiver.has_value()) {
            const auto key = method_key(*receiver, callee.value);
            const auto method = methods_.find(key);
            if (method != methods_.end()) {
                resolved_expressions_[&callee].function = method->second.declaration;
                if (method->second.declaration->is_private
                    && module_key(method->second.file_index) != module_key(current_file_)) {
                    report(current_file_, "private method cannot be called from another module");
                    return std::nullopt;
                }
                const auto &method_decl = *method->second.declaration;
                if (!callee.type_arguments.empty()) {
                    report(current_file_, "methods cannot declare type parameters", callee.span);
                    return std::nullopt;
                }
                const auto owner
                    = receiver->kind == HIRType::Kind::Pointer && receiver->name.empty()
                    ? type_table_.records[receiver->arguments.front()]
                    : *receiver;
                const auto type_arguments = owner.arguments;
                expression_type_arguments_[&expression] = type_arguments;
                if (method_decl.uses.has_value())
                    for (const auto &effect : *method_decl.uses)
                        require_effect(type_table_.substitute(type_of(effect),
                                           symbols_.parameters.at(&method_decl), type_arguments),
                            expression.span);
                if (method_decl.parameters.empty()) {
                    report(current_file_, "value method call requires a first parameter",
                        expression.span);
                    return std::nullopt;
                }
                const auto first
                    = bind_self(type_table_.substitute(type_of(method_decl.parameters.front().type),
                                    symbols_.parameters.at(&method_decl), type_arguments),
                        *receiver);
                const auto pointee = first.kind == HIRType::Kind::Pointer && first.name.empty()
                    ? type_table_.records[first.arguments.front()]
                    : first;
                const bool address = first.kind == HIRType::Kind::Pointer
                    && same_type(pointee, *receiver) && is_location(*callee.children.front());
                resolved_expressions_[&callee].method_base = address
                    ? ResolvedExpression::MethodBase::Address
                    : ResolvedExpression::MethodBase::Value;
                return check_function_call(method_decl, arguments, type_arguments,
                    std::pair { callee.children.front().get(), address ? first : *receiver });
            }
        }
    }
    report(current_file_, "unknown function, method, or variant constructor");
    return std::nullopt;
}

bool TypeChecker::implements_effect(
    const HIRType &provider, const EffectDecl &effect, const std::vector<TypeId> &arguments) const
{
    for (const auto &operation : effect.operations) {
        const auto found = handlers_.find(method_key(provider, operation.name));
        if (found == handlers_.end())
            return false;
        const auto &method = *found->second.declaration;
        if (!method.receiver.has_value() || !same_receiver(type_of(method.receiver->type), provider)
            || method.parameters.size() != operation.parameters.size())
            return false;
        for (std::size_t index = 0; index < operation.parameters.size(); ++index) {
            const auto expected = type_table_.substitute(type_of(operation.parameters[index].type),
                symbols_.parameters.at(&effect), arguments);
            if (!same_type(type_of(method.parameters[index].type), expected))
                return false;
        }
    }
    return true;
}

std::optional<TypeChecker::HandlerSelection> TypeChecker::select_handler(
    const HIRType &effect, SourceSpan span)
{
    const auto found = effects_.find(symbol_key(effect.name, current_file_));
    const auto *declaration = effect.effect_declaration != 0
        ? symbols_.effect_sources.at(effect.effect_declaration)
        : (found == effects_.end() ? nullptr : found->second.declaration);
    if (declaration == nullptr)
        return std::nullopt;
    for (auto scope = handler_scopes_.rbegin(); scope != handler_scopes_.rend(); ++scope) {
        std::optional<HandlerSelection> selected;
        for (std::size_t index = 0; index < scope->entries.size(); ++index) {
            if (std::ranges::any_of(disabled_handlers_, [&](const auto &disabled) {
                    return disabled.first == scope->expression
                        && disabled.second == type_key(effect);
                }))
                continue;
            if (!implements_effect(scope->entries[index].type, *declaration, effect.arguments))
                continue;
            if (selected.has_value()) {
                report(current_file_, "ambiguous handler for effect `" + effect.name + "`", span);
                return HandlerSelection { };
            }
            selected = HandlerSelection { scope->expression, effect, declaration, index };
        }
        if (selected.has_value())
            return selected;
    }
    return std::nullopt;
}

void TypeChecker::require_effect(const HIRType &effect, SourceSpan span)
{
    if (auto selected = select_handler(effect, span); selected.has_value()) {
        if (selected->owner == nullptr)
            return;
        auto &selections = handle_selections_[selected->owner];
        if (std::none_of(selections.begin(), selections.end(), [&](const auto &existing) {
                return type_key(existing.effect) == type_key(effect);
            }))
            selections.push_back(*selected);
        return;
    }
    if (current_function_ != nullptr) {
        direct_effects_[current_function_].insert(type_key(effect));
        effect_types_.insert_or_assign(type_key(effect), type_table_.intern(effect));
    }
}

std::optional<HIRType> TypeChecker::infer_field(const Expr &expression)
{
    auto base = infer_expression(*expression.children.front());
    if (!base.has_value()) {
        return std::nullopt;
    }
    if (base->kind == HIRType::Kind::Never) {
        return never_type();
    }
    while (true) {
        const auto normalized = resolve_alias(*base);
        if (normalized.kind != HIRType::Kind::Pointer)
            break;
        if (normalized.name.empty() && normalized.arguments.size() == 1) {
            base = type_table_.records[normalized.arguments.front()];
        } else {
            HIRType pointee = normalized;
            pointee.kind = HIRType::Kind::Named;
            base = std::move(pointee);
        }
    }
    if (base->kind == HIRType::Kind::Slice) {
        if (expression.value == "len") {
            const auto found = types_.find("usize");
            return found == types_.end() ? named_type("usize")
                                         : builtin_type(found->second.declaration, "usize");
        }
        if (expression.value == "ptr") {
            HIRType pointer;
            pointer.kind = HIRType::Kind::Pointer;
            const auto &element = type_table_.records[base->arguments.front()];
            if (element.kind == HIRType::Kind::Named) {
                pointer = element;
                pointer.kind = HIRType::Kind::Pointer;
            } else {
                pointer.arguments.push_back(type_table_.intern(element));
            }
            return pointer;
        }
        report(current_file_, "unknown slice field `" + expression.value + "`");
        return std::nullopt;
    }
    const auto *structure = find_structure(*base);
    if (structure == nullptr) {
        report(current_file_, "field access requires a structure value");
        return std::nullopt;
    }
    const auto field = std::find_if(structure->fields.begin(), structure->fields.end(),
        [&](const auto &item) { return item.name == expression.value; });
    if (field == structure->fields.end()) {
        report(current_file_, "unknown structure field `" + expression.value + "`");
        return std::nullopt;
    }
    if (field->is_private && module_key(type_decl_file(*structure)) != module_key(current_file_)) {
        report(current_file_, "private field cannot be accessed from another module");
        return std::nullopt;
    }
    return type_table_.substitute(
        type_of(field->type), symbols_.parameters.at(structure), base->arguments);
}

std::optional<HIRType> TypeChecker::infer_index(const Expr &expression)
{
    if (expression.children.size() != 2) {
        report(current_file_, "invalid slice index expression", expression.span);
        return std::nullopt;
    }
    const auto base = infer_expression(*expression.children.front());
    const auto index = infer_expression(*expression.children.back());
    if (!base.has_value() || !index.has_value())
        return std::nullopt;
    if (base->kind != HIRType::Kind::Slice || base->arguments.size() != 1) {
        report(current_file_, "indexing requires a slice", expression.span);
        return std::nullopt;
    }
    if (!integer_or_deferred_type(*index))
        report(current_file_, "slice index must be an integer", expression.children.back()->span);
    return type_table_.records[base->arguments.front()];
}

std::optional<HIRType> TypeChecker::check_function_call(const FuncDecl &function,
    const std::vector<const Expr *> &arguments, const std::vector<TypeId> &type_arguments,
    std::optional<std::pair<const Expr *, HIRType>> implicit_first)
{
    if (type_arguments.size() != function.type_parameters.size()) {
        if (!function.type_parameters.empty())
            report(current_file_, "wrong number of function type arguments");
    }
    if (type_arguments.size() == function.type_parameters.size()) {
        for (std::size_t index = 0; index < function.type_parameter_constraints.size(); ++index) {
            if (!function.type_parameter_constraints[index].has_value())
                continue;
            auto constraint
                = type_table_.substitute(type_of(*function.type_parameter_constraints[index]),
                    symbols_.parameters.at(&function), type_arguments);
            std::unordered_set<std::string> active;
            if (!satisfies_interface(
                    type_table_.records[type_arguments[index]], constraint, active)) {
                report(current_file_,
                    "function type argument does not satisfy its interface constraint",
                    type_table_.records[type_arguments[index]].span);
            }
        }
    }
    std::vector<HIRType> parameter_types;
    parameter_types.reserve(function.parameters.size());
    for (const auto &parameter : function.parameters) {
        auto bound = type_table_.substitute(
            type_of(parameter.type), symbols_.parameters.at(&function), type_arguments);
        if (function.method_owner.has_value()) {
            auto owner = type_table_.substitute(
                type_of(*function.method_owner), symbols_.parameters.at(&function), type_arguments);
            bound = bind_self(bound, owner);
        }
        parameter_types.push_back(std::move(bound));
    }
    check_argument_count(arguments,
        function.parameters.size() - static_cast<std::size_t>(implicit_first.has_value()));
    const auto count
        = std::min(arguments.size() + static_cast<std::size_t>(implicit_first.has_value()),
            parameter_types.size());
    for (std::size_t index = 0; index < count; ++index) {
        const auto &parameter = parameter_types[index];
        const auto *argument = implicit_first.has_value() && index == 0
            ? implicit_first->first
            : arguments[index - static_cast<std::size_t>(implicit_first.has_value())];
        const auto actual = implicit_first.has_value() && index == 0
            ? std::optional<HIRType> { implicit_first->second }
            : infer_expression(*argument, &parameter);
        if (!actual.has_value())
            continue;
        if (!same_or_deferred_type(*actual, parameter)) {
            const auto expected_text = type_table_.display(type_table_.intern(parameter));
            const auto actual_text = type_table_.display(type_table_.intern(*actual));
            report(current_file_,
                std::format("argument {} type mismatch: expected `{}`, got `{}`", index + 1,
                    expected_text, actual_text),
                argument->span);
        }
    }
    for (std::size_t index = count - static_cast<std::size_t>(implicit_first.has_value());
        index < arguments.size(); ++index) {
        infer_expression(*arguments[index]);
    }
    if (!function.return_type.has_value())
        return unit_type();
    auto result = type_table_.substitute(
        type_of(*function.return_type), symbols_.parameters.at(&function), type_arguments);
    if (function.method_owner.has_value()) {
        auto owner = type_table_.substitute(
            type_of(*function.method_owner), symbols_.parameters.at(&function), type_arguments);
        result = bind_self(result, owner);
    }
    return result;
}

bool TypeChecker::check_argument_count(
    const std::vector<const Expr *> &arguments, std::size_t expected)
{
    if (arguments.size() == expected)
        return true;
    report(current_file_, "wrong number of arguments");
    return false;
}

std::optional<HIRType> TypeChecker::check_variant_call(const VariantRef &reference,
    const std::vector<TypeId> &type_arguments, const std::vector<const Expr *> &arguments,
    const HIRType *expected)
{
    const auto &variant = *reference.variant;
    const auto &declaration = *reference.enum_declaration;
    std::vector<TypeId> resolved_arguments = type_arguments;
    const auto normalized_expected = expected == nullptr ? HIRType { } : resolve_alias(*expected);
    const auto *expected_reference = expected == nullptr ? nullptr : type_ref(normalized_expected);
    const auto *expected_declaration
        = expected_reference == nullptr ? nullptr : expected_reference->declaration;
    if (resolved_arguments.empty() && expected != nullptr
        && normalized_expected.kind == HIRType::Kind::Named && expected_declaration == &declaration
        && normalized_expected.arguments.size() == declaration.parameters.size()) {
        resolved_arguments = normalized_expected.arguments;
    }
    if (resolved_arguments.size() != declaration.parameters.size()
        || std::ranges::any_of(resolved_arguments, [&](TypeId id) {
               const auto &argument = type_table_.records[id];
               return argument.kind == HIRType::Kind::Named && argument.name.empty()
                   && argument.arguments.empty();
           })) {
        if (!declaration.parameters.empty()) {
            report(current_file_, "cannot infer enum type arguments");
            return std::nullopt;
        }
    }
    auto enum_type = builtin_type(&declaration, declaration.name);
    enum_type.arguments = resolved_arguments;
    if (variant.payload.has_value()) {
        if (arguments.size() != 1) {
            report(current_file_, "variant constructor requires one payload");
        } else {
            const auto payload_type = substitute_payload(enum_type, type_of(*variant.payload));
            const auto actual = infer_expression(*arguments.front(), &payload_type);
            if (actual.has_value() && !same_or_deferred_type(*actual, payload_type)) {
                report(current_file_, "variant payload type does not match");
            }
        }
    } else if (!arguments.empty()) {
        report(current_file_, "variant constructor does not accept a payload");
    }
    return enum_type;
}

bool TypeChecker::same_receiver(const HIRType &receiver, const HIRType &value) const
{
    if (receiver.kind != value.kind)
        return false;
    const auto *left = declaration_for(receiver);
    const auto *right = declaration_for(value);
    if (left != nullptr || right != nullptr)
        return left == right;
    return receiver_base_name(receiver) == receiver_base_name(value);
}

[[nodiscard]] const TypeDecl *TypeChecker::find_structure(const HIRType &type) const
{
    const auto *reference = type_ref(type);
    if (reference == nullptr
        || representation_kind(*reference->declaration) != TypeDecl::Kind::Struct) {
        return nullptr;
    }
    return &representation_decl(*reference->declaration);
}

[[nodiscard]] const TypeDecl *TypeChecker::find_enum(const HIRType &type) const
{
    const auto normalized = resolve_alias(type);
    if (normalized.kind != HIRType::Kind::Named) {
        return nullptr;
    }
    const auto *reference = type_ref(normalized);
    if (reference == nullptr
        || representation_kind(*reference->declaration) != TypeDecl::Kind::Enum) {
        return nullptr;
    }
    return &representation_decl(*reference->declaration);
}

[[nodiscard]] const VariantDecl *TypeChecker::find_variant(
    const TypeDecl &enum_type, std::string_view name) const
{
    const auto found = std::find_if(enum_type.variants.begin(), enum_type.variants.end(),
        [&](const auto &variant) { return variant.name == name; });
    return found == enum_type.variants.end() ? nullptr : &*found;
}

[[nodiscard]] HIRType TypeChecker::named_type_with_arguments(
    const std::string &name, const std::vector<TypeId> &arguments) const
{
    const auto *reference = type_ref(named_type(name));
    HIRType type
        = reference == nullptr ? named_type(name) : builtin_type(reference->declaration, name);
    type.arguments = arguments;
    return type;
}

[[nodiscard]] HIRType TypeChecker::substitute_payload(
    const HIRType &enum_type, const HIRType &payload) const
{
    const auto normalized = resolve_alias(enum_type);
    const auto *reference = type_ref(normalized);
    if (reference == nullptr) {
        return payload;
    }
    const auto &declaration = representation_decl(*reference->declaration);
    const auto &parameters = symbols_.parameters.at(&declaration);
    if (normalized.arguments.size() != parameters.size()) {
        return payload;
    }
    return type_table_.substitute(payload, parameters, normalized.arguments);
}

std::optional<std::vector<TypeId>> TypeChecker::infer_function_type_arguments(const Expr &call,
    const FuncDecl &function, const std::vector<const Expr *> &arguments,
    const std::vector<TypeId> &explicit_arguments, const HIRType *expected)
{
    static_cast<void>(expected);
    if (!explicit_arguments.empty()) {
        if (explicit_arguments.size() != function.type_parameters.size()) {
            report(current_file_, "wrong number of function type arguments");
            return std::nullopt;
        }
        for (const auto &argument : explicit_arguments)
            validate_type(type_table_.records[argument], current_file_,
                current_function_ == nullptr ? std::vector<std::string> { }
                                             : current_function_->type_parameters);
        auto normalized = explicit_arguments;
        for (auto &argument : normalized) {
            auto resolved = type_table_.records[argument];
            normalize_type_identity(resolved);
            argument = type_table_.intern(resolved);
        }
        return normalized;
    }
    if (function.type_parameters.empty())
        return std::vector<TypeId> { };
    if (const auto found = solved_call_arguments_.find(&call);
        found != solved_call_arguments_.end())
        return found->second;

    const auto before = diagnostics_.size();
    for (const auto *argument : arguments)
        infer_expression(*argument);
    if (diagnostics_.size() == before)
        report(current_file_, "cannot infer function type arguments", call.span);
    return std::nullopt;
}

[[nodiscard]] HIRType TypeChecker::bind_self(const HIRType &type, const HIRType &owner) const
{
    if (type.parameter != 0 && type.kind == HIRType::Kind::Named && type.name == self_type_name)
        return owner;
    HIRType result = type;
    if (type.parameter != 0 && type.kind == HIRType::Kind::Pointer && type.name == self_type_name) {
        result = owner;
        result.kind = HIRType::Kind::Pointer;
    } else {
        for (auto &argument : result.arguments)
            argument = type_table_.intern(bind_self(type_table_.records[argument], owner));
    }
    return result;
}

void TypeChecker::normalize_type_identity(HIRType &type) const
{
    if (type.parameter != 0)
        return;
    if (type.kind == HIRType::Kind::Named) {
        const auto *declaration = declaration_for(type);
        if (declaration != nullptr) {
            type.symbol = symbols_.id(declaration);
            type.name = declaration->name;
        } else if (type.effect_declaration != 0) {
            type.name = symbols_.effect_sources.at(type.effect_declaration)->name;
        }
    } else if (type.kind == HIRType::Kind::Pointer && !type.name.empty()) {
        auto pointee = named_type(type.name);
        pointee.arguments = type.arguments;
        pointee.symbol = type.symbol;
        pointee.span = type.span;
        const auto *declaration = declaration_for(pointee);
        if (declaration != nullptr) {
            type.name = declaration->name;
            type.symbol = symbols_.id(declaration);
        }
    }
    for (auto &argument : type.arguments) {
        auto resolved = type_table_.records[argument];
        normalize_type_identity(resolved);
        argument = type_table_.intern(resolved);
    }
}

[[nodiscard]] HIRType TypeChecker::resolve_alias(const HIRType &type) const
{
    auto bound = type;
    normalize_type_identity(bound);
    const auto id = type_table_.intern(std::move(bound));
    type_table_.complete_instances();
    return type_table_.records[type_table_.resolve_alias(id)];
}

[[nodiscard]] bool TypeChecker::same_type(const HIRType &left, const HIRType &right) const
{
    // Never coerces at checked expression boundaries; it is not type equality.
    if (left.kind == HIRType::Kind::Never || right.kind == HIRType::Kind::Never)
        return true;
    const auto a = type_table_.intern(resolve_alias(left));
    const auto b = type_table_.intern(resolve_alias(right));
    return type_table_.equivalent(a, b);
}

[[nodiscard]] bool TypeChecker::contains_current_type_parameter(const HIRType &type) const
{
    if (current_function_ == nullptr || current_function_->type_parameters.empty())
        return false;
    const auto &parameters = symbols_.parameters.at(current_function_);
    if (type.parameter != 0 && std::ranges::find(parameters, type.parameter) != parameters.end())
        return true;
    std::unordered_set<TypeId> visited;
    const auto contains = [&](TypeId id, const auto &self) -> bool {
        if (id >= type_table_.records.size() || !visited.insert(id).second)
            return false;
        const auto &record = type_table_.records[id];
        if (record.parameter != 0
            && std::ranges::find(parameters, record.parameter) != parameters.end())
            return true;
        return std::ranges::any_of(
            record.arguments, [&](TypeId argument) { return self(argument, self); });
    };
    return std::ranges::any_of(
        type.arguments, [&](TypeId argument) { return contains(argument, contains); });
}

[[nodiscard]] bool TypeChecker::same_or_deferred_type(const HIRType &left, const HIRType &right)
{
    if (same_type(left, right))
        return true;
    if (!contains_current_type_parameter(left) && !contains_current_type_parameter(right))
        return false;
    const auto can_be_equal
        = [&](const HIRType &left_type, const HIRType &right_type, const auto &self) -> bool {
        const auto a = resolve_alias(left_type);
        const auto b = resolve_alias(right_type);
        if (a.kind == HIRType::Kind::Never || b.kind == HIRType::Kind::Never
            || is_current_type_parameter(a) || is_current_type_parameter(b))
            return true;
        if (a.kind != b.kind || a.symbol != b.symbol || a.effect_declaration != b.effect_declaration
            || a.parameter != b.parameter
            || ((a.symbol == 0 && a.effect_declaration == 0 && a.parameter == 0)
                && a.name != b.name)
            || a.arguments.size() != b.arguments.size())
            return false;
        for (std::size_t index = 0; index < a.arguments.size(); ++index)
            if (!self(type_table_.records[a.arguments[index]],
                    type_table_.records[b.arguments[index]], self))
                return false;
        return true;
    };
    if (!can_be_equal(left, right, can_be_equal))
        return false;
    record_type_constraint(HIRTypeConstraint::Kind::Equal, left, right, active_span_);
    return true;
}

[[nodiscard]] bool TypeChecker::is_current_type_parameter(const HIRType &type) const
{
    const auto normalized = resolve_alias(type);
    if (normalized.kind != HIRType::Kind::Named || normalized.parameter == 0
        || !normalized.arguments.empty() || current_function_ == nullptr)
        return false;
    const auto &parameters = symbols_.parameters.at(current_function_);
    return std::ranges::find(parameters, normalized.parameter) != parameters.end();
}

[[nodiscard]] bool TypeChecker::integer_or_deferred_type(const HIRType &type)
{
    if (is_integer_type(type))
        return true;
    if (!is_current_type_parameter(type))
        return false;
    record_type_constraint(HIRTypeConstraint::Kind::Integer, type, std::nullopt, active_span_);
    return true;
}

[[nodiscard]] bool TypeChecker::boolean_or_deferred_type(const HIRType &type)
{
    if (is_scalar_value(type, bool_type_))
        return true;
    if (!is_current_type_parameter(type))
        return false;
    record_type_constraint(HIRTypeConstraint::Kind::Equal, type,
        builtin_type(bool_type_, bool_type_->name), active_span_);
    return true;
}

void TypeChecker::record_type_constraint(HIRTypeConstraint::Kind kind, const HIRType &left,
    std::optional<HIRType> right, SourceSpan span)
{
    if (current_function_ == nullptr || current_function_->type_parameters.empty())
        return;
    if (!contains_current_type_parameter(left)
        && (!right.has_value() || !contains_current_type_parameter(*right)))
        return;
    if (span.end_offset == 0)
        span = active_span_;
    span.file_index = current_file_;
    HIRTypeConstraint constraint;
    constraint.kind = kind;
    constraint.left = type_table_.intern(left);
    if (right.has_value())
        constraint.right = type_table_.intern(*right);
    constraint.span = span;
    auto &constraints = type_constraints_[current_function_];
    const auto duplicate = std::ranges::find_if(constraints, [&](const auto &candidate) {
        return candidate.kind == constraint.kind && candidate.left == constraint.left
            && candidate.right == constraint.right && candidate.span.file_index == span.file_index
            && candidate.span.begin_offset == span.begin_offset;
    });
    if (duplicate == constraints.end())
        constraints.push_back(constraint);
}

[[nodiscard]] std::string TypeChecker::type_key(const HIRType &type) const
{
    return std::to_string(type_table_.intern(type));
}

} // namespace ryo::compiler
