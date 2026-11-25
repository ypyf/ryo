#include <format>
#include <ryo/compiler/core.hpp>
#include <ryo/compiler/primitives.hpp>
#include <ryo/compiler/semantic.hpp>

#include <llvm/ADT/APInt.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/ADT/StringRef.h>

#include <algorithm>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace ryo::compiler {
namespace {

struct SpanScope {
    SourceSpan &active;
    SourceSpan previous;
    ~SpanScope() { active = previous; }
};

[[nodiscard]] TypeExpr unit_type() { return TypeExpr { TypeExpr::Kind::Unit, { }, { }, { } }; }

[[nodiscard]] TypeExpr never_type() { return TypeExpr { TypeExpr::Kind::Never, { }, { }, { } }; }

[[nodiscard]] TypeExpr named_type(std::string name)
{
    TypeExpr type;
    type.kind = TypeExpr::Kind::Named;
    type.name = std::move(name);
    return type;
}

[[nodiscard]] std::optional<TypeExpr> type_from_syntax(const Expr &expression)
{
    if (expression.constructed_type.has_value())
        return expression.constructed_type;
    if (expression.kind == Expr::Kind::Name) {
        auto type = named_type(expression.value);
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

[[nodiscard]] TypeExpr builtin_type(const TypeDecl *declaration, std::string name)
{
    TypeExpr type = named_type(std::move(name));
    type.declaration = declaration;
    return type;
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
};

unsigned advance_resumes(unsigned states, unsigned count)
{
    unsigned result = 0;
    for (unsigned value = 0; value < 3; ++value)
        if (states & (1U << value))
            result |= 1U << std::min(2U, value + count);
    return result;
}

using ExpressionTypes = std::unordered_map<const Expr *, TypeExpr>;

unsigned count_resumes(const Expr &expression, const ExpressionTypes &types);
ResumeFlow analyze_resumes(
    const std::vector<StmtPtr> &statements, unsigned initial, const ExpressionTypes &types);

unsigned count_resumes(const Expr &expression, const ExpressionTypes &types)
{
    unsigned count = expression.kind == Expr::Kind::Resume ? 1U : 0U;
    for (const auto &child : expression.children)
        count = std::min(2U, count + count_resumes(*child, types));
    for (const auto &entry : expression.handlers)
        count = std::min(2U, count + count_resumes(*entry, types));
    if (!expression.body.empty()) {
        const auto flow = analyze_resumes(expression.body, 1U, types);
        const auto states = flow.normal | flow.returns;
        if (states & 4U)
            count = 2;
        else if (states & 2U)
            count = std::min(2U, count + 1U);
    }
    return count;
}

ResumeFlow analyze_statement_resumes(
    const Stmt &statement, unsigned initial, const ExpressionTypes &types)
{
    ResumeFlow result;
    const auto expression_count
        = statement.expression ? count_resumes(*statement.expression, types) : 0U;
    const auto after_expression = advance_resumes(initial, expression_count);
    if (statement.expression) {
        const auto found = types.find(statement.expression.get());
        if (found != types.end() && found->second.kind == TypeExpr::Kind::Never)
            return result;
    }
    if (statement.second_expression) {
        const auto found = types.find(statement.second_expression.get());
        if (found != types.end() && found->second.kind == TypeExpr::Kind::Never)
            return result;
    }
    switch (statement.kind) {
    case Stmt::Kind::Local:
    case Stmt::Kind::Assignment:
    case Stmt::Kind::Expression:
        result.normal = advance_resumes(after_expression,
            statement.second_expression ? count_resumes(*statement.second_expression, types) : 0U);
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
        const auto yes = analyze_resumes(statement.body, after_expression, types);
        const auto no = analyze_resumes(statement.else_body, after_expression, types);
        result.normal = yes.normal | no.normal;
        result.breaks = yes.breaks | no.breaks;
        result.continues = yes.continues | no.continues;
        result.returns = yes.returns | no.returns;
        break;
    }
    case Stmt::Kind::Switch:
        for (const auto &clause : statement.cases) {
            const auto branch = analyze_resumes(clause.body, after_expression, types);
            result.normal |= branch.normal;
            result.breaks |= branch.breaks;
            result.continues |= branch.continues;
            result.returns |= branch.returns;
        }
        break;
    case Stmt::Kind::While: {
        unsigned headers = initial;
        unsigned visited = 0;
        while (const auto pending = headers & ~visited) {
            visited |= pending;
            const auto condition = advance_resumes(pending, expression_count);
            result.normal |= condition;
            const auto body = analyze_resumes(statement.body, condition, types);
            result.normal |= body.breaks;
            result.returns |= body.returns;
            headers |= body.normal | body.continues;
        }
        break;
    }
    }
    return result;
}

ResumeFlow analyze_resumes(
    const std::vector<StmtPtr> &statements, unsigned initial, const ExpressionTypes &types)
{
    ResumeFlow result;
    result.normal = initial;
    for (const auto &statement : statements) {
        const auto next = analyze_statement_resumes(*statement, result.normal, types);
        result.normal = next.normal;
        result.breaks |= next.breaks;
        result.continues |= next.continues;
        result.returns |= next.returns;
    }
    return result;
}

} // namespace

SemanticAnalyzer::SemanticAnalyzer(const std::vector<SourceFile> &files)
    : files_(files)
{
    const auto &core = core_declarations();
    for (const auto &type : core) {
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
    for (const auto &effect : core_effects())
        effects_.emplace(effect.name, EffectRef { &effect, 0 });
    for (const auto &value : core_values()) {
        const auto found = types_.find(value.type);
        if (found != types_.end())
            values_.emplace(value.name, ValueRef { found->second.declaration, 0 });
    }
    for (const auto &declaration : core_handler_declarations()) {
        handlers_.emplace(declaration.receiver->type.name + "." + declaration.name,
            FunctionRef { &declaration, 0 });
    }
}

SemanticResult SemanticAnalyzer::analyze()
{
    collect_declarations();
    validate_type_cycles();
    validate_declarations();
    validate_function_bodies();
    validate_effect_contracts();
    record_type_references();
    if (main_count_ == 0) {
        report(0, "compilation unit must define exactly one `main` function");
    } else if (main_count_ > 1) {
        report(main_file_, "compilation unit must define exactly one `main` function");
    }
    std::unordered_map<const Expr *, HIRValueCategory> expression_categories;
    for (const auto &[expression, type] : expression_types_) {
        expression_categories.emplace(expression, classify_expression_category(*expression, type));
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
            binding.effect = selection.effect;
            binding.entry = selection.entry;
            for (const auto &operation : selection.declaration->operations) {
                const auto handler = handlers_.find(method_key(provider->second, operation.name));
                if (handler == handlers_.end())
                    continue;
                binding.operations.push_back({ operation.name, handler->second.declaration });
            }
            bindings.push_back(std::move(binding));
        }
    }
    auto typed = make_hir_program(files_, expression_types_, integer_constants_, boolean_constants_,
        expression_categories, expression_type_arguments_, resolved_expressions_,
        resolved_patterns_, resolved_type_references_, effect_calls_, selections);
    return SemanticResult { std::move(diagnostics_), std::move(typed) };
}

void SemanticAnalyzer::record_type_reference(
    const TypeExpr &type, const std::vector<std::string> &parameters)
{
    if (type.kind == TypeExpr::Kind::Named
        && std::find(parameters.begin(), parameters.end(), type.name) == parameters.end()) {
        if (const auto *declaration = declaration_for(type); declaration != nullptr) {
            resolved_type_references_.insert_or_assign(&type, declaration);
        }
    }
    for (const auto &argument : type.arguments) {
        record_type_reference(argument, parameters);
    }
}

void SemanticAnalyzer::record_type_references()
{
    for (const auto &file : files_) {
        for (const auto &top : file.declarations) {
            if (const auto *type = std::get_if<TypeDecl>(&top.value)) {
                for (const auto &constraint : type->parameter_constraints) {
                    if (constraint.has_value())
                        record_type_reference(*constraint, type->parameters);
                }
                for (const auto &field : type->fields) {
                    record_type_reference(field.type, type->parameters);
                }
                for (const auto &variant : type->variants) {
                    if (variant.payload.has_value()) {
                        record_type_reference(*variant.payload, type->parameters);
                    }
                }
                if (type->underlying.has_value()) {
                    record_type_reference(*type->underlying, type->parameters);
                }
                for (const auto &method : type->interface_methods) {
                    for (const auto &parameter : method.parameters) {
                        record_type_reference(parameter.type, type->parameters);
                    }
                    if (method.return_type.has_value()) {
                        record_type_reference(*method.return_type, type->parameters);
                    }
                }
                for (const auto &embedded : type->embedded_interfaces) {
                    record_type_reference(embedded, type->parameters);
                }
            } else if (const auto *function = std::get_if<FuncDecl>(&top.value)) {
                if (function->receiver.has_value()) {
                    record_type_reference(function->receiver->type, function->type_parameters);
                }
                for (const auto &parameter : function->parameters) {
                    record_type_reference(parameter.type, function->type_parameters);
                }
                for (const auto &constraint : function->type_parameter_constraints) {
                    if (constraint.has_value()) {
                        record_type_reference(*constraint, function->type_parameters);
                    }
                }
                if (function->return_type.has_value()) {
                    record_type_reference(*function->return_type, function->type_parameters);
                }
            }
        }
    }
}

HIRValueCategory SemanticAnalyzer::classify_expression_category(
    const Expr &expression, const TypeExpr &type) const
{
    const bool enum_variant = enum_variant_expressions_.contains(&expression);
    const bool is_location
        = (expression.kind == Expr::Kind::Name
              && !types_.contains(symbol_key(expression.value, current_file_))
              && !functions_.contains(symbol_key(expression.value, current_file_)))
        || (expression.kind == Expr::Kind::Selector && !enum_variant)
        || expression.kind == Expr::Kind::Index
        || (expression.kind == Expr::Kind::Unary && expression.value == "*");
    if (is_location)
        return HIRValueCategory::Location;
    if (type.kind == TypeExpr::Kind::Never)
        return HIRValueCategory::Never;
    return HIRValueCategory::Value;
}

void SemanticAnalyzer::report(std::size_t file_index, std::string message, SourceSpan span)
{
    if (span.end_offset <= span.begin_offset)
        span = active_span_;
    diagnostics_.push_back({ file_index, span, std::move(message) });
}

std::string SemanticAnalyzer::module_key(std::size_t file_index) const
{
    return file_index < files_.size() ? files_[file_index].module_path : std::string { };
}

std::string SemanticAnalyzer::symbol_key(std::string_view name, std::size_t file_index) const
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
            owner = imported->resolved_module_path.empty() ? imported->path
                                                           : imported->resolved_module_path;
            return "@" + owner + "::" + std::string(name.substr(separator + 1));
        }
    }
    return owner.empty() ? std::string(name) : "@" + owner + "::" + std::string(name);
}

std::string SemanticAnalyzer::type_declaration_key(const TypeDecl *declaration) const
{
    for (const auto &[key, reference] : types_)
        if (reference.declaration == declaration)
            return key;
    return { };
}

const SemanticAnalyzer::TypeRef *SemanticAnalyzer::type_ref(const TypeExpr &type) const
{
    if (type.declaration != nullptr) {
        for (const auto &[key, reference] : types_) {
            static_cast<void>(key);
            if (reference.declaration == type.declaration)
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

std::string SemanticAnalyzer::method_key(const TypeExpr &receiver, std::string_view name) const
{
    const auto *declaration = receiver.kind == TypeExpr::Kind::Pointer ? receiver.declaration
                                                                       : declaration_for(receiver);
    auto owner = declaration == nullptr ? symbol_key(receiver_base_name(receiver), current_file_)
                                        : type_declaration_key(declaration);
    return owner + "." + std::string(name);
}

void SemanticAnalyzer::collect_declarations()
{
    for (std::size_t file_index = 0; file_index < files_.size(); ++file_index) {
        for (const auto &top : files_[file_index].declarations) {
            if (const auto *type = std::get_if<TypeDecl>(&top.value)) {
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
                const auto receiver_name = receiver_base_name(function->receiver->type);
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

std::string SemanticAnalyzer::receiver_base_name(const TypeExpr &type)
{
    if (type.kind == TypeExpr::Kind::Pointer || type.kind == TypeExpr::Kind::Named) {
        return type.name;
    }
    return { };
}

void SemanticAnalyzer::validate_declarations()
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

void SemanticAnalyzer::validate_effect_decl(const EffectDecl &effect, std::size_t file_index)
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
            validate_type(parameter.type, file_index, effect.parameters);
        }
        if (operation.return_type.has_value())
            validate_type(*operation.return_type, file_index, effect.parameters);
    }
}

void SemanticAnalyzer::validate_type_cycles()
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
        const auto add_references = [&](const TypeExpr &type, const auto &self) -> void {
            if (type.kind == TypeExpr::Kind::Named) {
                const auto target = types_.find(symbol_key(type.name, reference.file_index));
                if (target != types_.end()
                    && target->second.declaration->kind == TypeDecl::Kind::Interface) {
                    edges.push_back(target->first);
                }
            }
            for (const auto &argument : type.arguments)
                self(argument, self);
        };
        for (const auto &constraint : declaration.parameter_constraints) {
            if (constraint.has_value())
                add_references(*constraint, add_references);
        }
        for (const auto &embedded : declaration.embedded_interfaces) {
            add_references(embedded, add_references);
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

void SemanticAnalyzer::visit_type_declaration(const std::string &name,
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
        const auto visit = [&](const TypeExpr &type, const auto &self) -> void {
            if (type.kind == TypeExpr::Kind::Pointer || type.kind == TypeExpr::Kind::Unit) {
                return;
            }
            if (type.kind == TypeExpr::Kind::Named) {
                const auto target = types_.find(symbol_key(type.name, found->second.file_index));
                if (target != types_.end()) {
                    visit_type_declaration(target->first, colors, reported);
                }
            }
            for (const auto &argument : type.arguments) {
                self(argument, self);
            }
        };
        if (declaration.underlying.has_value()) {
            visit(*declaration.underlying, visit);
        }
        for (const auto &field : declaration.fields) {
            visit(field.type, visit);
        }
        for (const auto &variant : declaration.variants) {
            if (variant.payload.has_value()) {
                visit(*variant.payload, visit);
            }
        }
    }
    color = 2;
}

void SemanticAnalyzer::validate_type_decl(const TypeDecl &type, std::size_t file_index)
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
            validate_type(field.type, file_index, type.parameters);
        }
    }
    if (type.kind == TypeDecl::Kind::Enum) {
        for (const auto &variant : type.variants) {
            if (!names.insert(variant.name).second) {
                report(file_index, "duplicate enum variant `" + variant.name + "`");
            }
            if (variant.payload.has_value()) {
                validate_type(*variant.payload, file_index, type.parameters);
            }
        }
    }
    if (type.underlying.has_value()) {
        validate_type(*type.underlying, file_index, type.parameters);
    }
    for (const auto &constraint : type.parameter_constraints) {
        if (constraint.has_value())
            validate_type(*constraint, file_index, type.parameters, true);
    }
    if (type.kind == TypeDecl::Kind::Interface) {
        std::unordered_set<std::string> methods;
        for (const auto &method : type.interface_methods) {
            if (!methods.insert(method.name).second)
                report(file_index, "duplicate interface method `" + method.name + "`", method.span);
            for (const auto &parameter : method.parameters)
                validate_type(parameter.type, file_index, type.parameters);
            if (method.return_type.has_value())
                validate_type(*method.return_type, file_index, type.parameters);
        }
        for (const auto &embedded : type.embedded_interfaces)
            validate_type(embedded, file_index, type.parameters, true);
    }
}

void SemanticAnalyzer::validate_func_decl(const FuncDecl &function, std::size_t file_index)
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
        if (function.is_handler)
            report(file_index, "external declarations cannot be handlers", function.span);
        if (!function.body.empty())
            report(file_index, "external function cannot have a body", function.span);
        if (function.external_symbol->empty())
            report(file_index, "external symbol cannot be empty", function.span);
    }
    if (function.uses.has_value()) {
        std::unordered_set<std::string> listed;
        for (const auto &effect : *function.uses) {
            const auto found = effects_.find(symbol_key(effect.name, file_index));
            if (effect.kind != TypeExpr::Kind::Named || found == effects_.end()) {
                report(file_index, "unknown effect `" + effect.name + "`", effect.span);
                continue;
            }
            if (found->second.declaration->is_private
                && module_key(found->second.file_index) != module_key(file_index))
                report(file_index, "private effect cannot be referenced from another module",
                    effect.span);
            effect.effect_declaration = found->second.declaration;
            if (found->second.declaration->parameters.size() != effect.arguments.size())
                report(file_index, "wrong number of effect type arguments", effect.span);
            if (!listed.insert(type_key(effect)).second)
                report(file_index, "duplicate effect in uses", effect.span);
            for (const auto &argument : effect.arguments)
                validate_type(argument, file_index, generic_parameters);
        }
    }
    for (std::size_t index = 0; index < function.type_parameter_constraints.size(); ++index) {
        if (function.type_parameter_constraints[index].has_value()) {
            validate_type(
                *function.type_parameter_constraints[index], file_index, generic_parameters, true);
        }
    }
    if (function.receiver.has_value()) {
        names.insert(function.receiver->name);
        validate_type(function.receiver->type, file_index, generic_parameters);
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
        validate_type(*function.method_owner, file_index, generic_parameters);
    }
    for (const auto &parameter : function.parameters) {
        if (!names.insert(parameter.name).second) {
            report(file_index, "duplicate function parameter `" + parameter.name + "`");
        }
        validate_type(parameter.type, file_index, generic_parameters);
    }
    if (function.return_type.has_value()) {
        validate_type(*function.return_type, file_index, generic_parameters);
    }
    if (function.receiver.has_value()) {
        const auto receiver = function.receiver->type;
        if (receiver.kind == TypeExpr::Kind::Unit)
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

void SemanticAnalyzer::validate_type(const TypeExpr &type, std::size_t file_index,
    const std::vector<std::string> &parameters, bool constraint_position)
{
    if (type.kind == TypeExpr::Kind::Unit) {
        return;
    }
    if (type.kind == TypeExpr::Kind::Never) {
        report(file_index, "`Never` is not a source-level type", type.span);
        return;
    }
    if (type.kind == TypeExpr::Kind::Slice) {
        if (type.arguments.size() != 1) {
            report(file_index, "slice type requires one element type", type.span);
            return;
        }
        validate_type(type.arguments.front(), file_index, parameters, false);
        return;
    }
    if (type.kind == TypeExpr::Kind::Pointer) {
        if (type.name.empty()) {
            if (type.arguments.size() != 1) {
                report(file_index, "pointer type requires one pointee type", type.span);
                return;
            }
            validate_type(type.arguments.front(), file_index, parameters, false);
            return;
        }
        for (const auto &argument : type.arguments)
            validate_type(argument, file_index, parameters, false);
    }
    const bool is_parameter
        = std::find(parameters.begin(), parameters.end(), type.name) != parameters.end();
    const auto key = symbol_key(type.name, file_index);
    auto declaration = types_.find(key);
    if (declaration == types_.end() && type.name.find('.') == std::string::npos) {
        const auto core = types_.find(type.name);
        if (core != types_.end()
            && std::ranges::any_of(core_declarations(),
                [&](const TypeDecl &candidate) { return &candidate == core->second.declaration; }))
            declaration = core;
    }
    if (!is_parameter && declaration == types_.end()) {
        report(file_index, "unknown type `" + type.name + "`", type.span);
        if (type.kind == TypeExpr::Kind::Pointer)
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
    if (declaration != types_.end())
        type.declaration = declaration->second.declaration;
    if ((type.kind == TypeExpr::Kind::Named || type.kind == TypeExpr::Kind::Pointer)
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
                if (std::find(
                        parameters.begin(), parameters.end(), type.arguments[constraint_index].name)
                    != parameters.end()) {
                    continue;
                }
                auto substituted = substitute(
                    *constraint, type_decl->second.declaration->parameters, type.arguments);
                std::unordered_set<std::string> active;
                if (!satisfies_interface(type.arguments[constraint_index], substituted, active)) {
                    report(file_index,
                        "type argument for `"
                            + type_decl->second.declaration->parameters[constraint_index]
                            + "` does not satisfy its interface constraint",
                        type.arguments[constraint_index].span);
                }
            }
        }
    }
    for (const auto &argument : type.arguments) {
        validate_type(argument, file_index, parameters, constraint_position);
    }
}

[[nodiscard]] const TypeDecl &SemanticAnalyzer::representation_decl(const TypeDecl &type) const
{
    std::unordered_set<const TypeDecl *> seen;
    const auto *current = &type;
    while ((current->kind == TypeDecl::Kind::Alias || current->kind == TypeDecl::Kind::NewType)
        && current->underlying.has_value() && current->underlying->kind == TypeExpr::Kind::Named) {
        if (!seen.insert(current).second) {
            break;
        }
        const auto found = types_.find(symbol_key(current->underlying->name, type_decl_file(type)));
        if (found == types_.end() || found->second.declaration == current) {
            break;
        }
        current = found->second.declaration;
    }
    return *current;
}

[[nodiscard]] TypeDecl::Kind SemanticAnalyzer::representation_kind(const TypeDecl &type) const
{
    return representation_decl(type).kind;
}

[[nodiscard]] bool SemanticAnalyzer::representation_has_field(
    const TypeDecl &type, std::string_view field_name) const
{
    const auto &representation = representation_decl(type);
    return std::any_of(representation.fields.begin(), representation.fields.end(),
        [&](const auto &field) { return field.name == field_name; });
}

void SemanticAnalyzer::validate_function_bodies()
{
    for (std::size_t file_index = 0; file_index < files_.size(); ++file_index) {
        for (const auto &top : files_[file_index].declarations) {
            if (const auto *function = std::get_if<FuncDecl>(&top.value); function != nullptr
                && !function->is_handler && !function->external_symbol.has_value()) {
                check_function(*function, file_index);
            }
        }
    }
}

void SemanticAnalyzer::validate_effect_contracts()
{
    for (std::size_t file_index = 0; file_index < files_.size(); ++file_index) {
        for (const auto &top : files_[file_index].declarations) {
            const auto *function = std::get_if<FuncDecl>(&top.value);
            if (function == nullptr || function->is_handler)
                continue;
            std::unordered_set<std::string> allowed;
            if (function->uses.has_value())
                for (const auto &effect : *function->uses)
                    allowed.insert(type_key(effect));
            for (const auto &effect : direct_effects_[function]) {
                if (!allowed.contains(effect))
                    report(file_index,
                        "effect `"
                            + (effect_types_.contains(effect) ? effect_types_.at(effect).name
                                                              : effect)
                            + "` exceeds uses bound",
                        function->span);
            }
        }
    }
}

void SemanticAnalyzer::check_function(const FuncDecl &function, std::size_t file_index)
{
    current_file_ = file_index;
    current_function_ = &function;
    loop_depth_ = 0;
    scopes_.clear();
    scopes_.emplace_back();
    handler_scopes_.clear();
    if (function.receiver.has_value()) {
        add_local(function.receiver->name, function.receiver->type);
    }
    for (const auto &parameter : function.parameters) {
        add_local(parameter.name, parameter.type);
    }
    check_block(function.body, false);
    if (function.return_type.has_value() && block_can_fall_through(function.body)) {
        report(current_file_, "function may exit without returning a value");
    }
    scopes_.clear();
    handler_scopes_.clear();
    current_function_ = nullptr;
}

void SemanticAnalyzer::check_block(const std::vector<StmtPtr> &statements, bool create_scope)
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

void SemanticAnalyzer::check_statement(const Stmt &statement)
{
    SpanScope span_scope { active_span_, active_span_ };
    active_span_ = statement.span;
    switch (statement.kind) {
    case Stmt::Kind::Local: {
        const auto actual = infer_expression(*statement.expression,
            statement.declared_type.has_value() ? &*statement.declared_type : nullptr);
        if (statement.declared_type.has_value()) {
            const auto &expected = *statement.declared_type;
            if (!actual.has_value() || !same_type(*actual, expected)) {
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
        if (left.has_value() && right.has_value() && !same_type(*left, *right)) {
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

[[nodiscard]] bool SemanticAnalyzer::block_can_fall_through(
    const std::vector<StmtPtr> &statements) const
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

[[nodiscard]] bool SemanticAnalyzer::statement_can_fall_through(const Stmt &statement) const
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
            if (found != expression_types_.end() && found->second.kind == TypeExpr::Kind::Never) {
                return false;
            }
        }
        if (statement.second_expression != nullptr) {
            const auto found = expression_types_.find(statement.second_expression.get());
            if (found != expression_types_.end() && found->second.kind == TypeExpr::Kind::Never) {
                return false;
            }
        }
        return true;
    }
    return true;
}

void SemanticAnalyzer::add_local(const std::string &name, const TypeExpr &type)
{
    if (!scopes_.back().emplace(name, type).second) {
        report(current_file_, "duplicate local name `" + name + "`");
    }
}

void SemanticAnalyzer::check_condition(const Expr &expression)
{
    const auto type = infer_expression(expression);
    if (type.has_value() && type->kind != TypeExpr::Kind::Never
        && !is_scalar_value(*type, types_.at("bool").declaration)) {
        report(current_file_, "condition must have type `bool`");
    }
}

void SemanticAnalyzer::check_if_case(const Stmt &statement)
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

std::optional<SemanticAnalyzer::EnumPatternInfo> SemanticAnalyzer::check_enum_pattern(
    const EnumPattern &pattern, const TypeExpr &inspected, const TypeDecl &enum_type,
    std::string_view context)
{
    const auto &matched_type = pattern.enum_type;
    const auto matched_ref = types_.find(symbol_key(matched_type.name, current_file_));
    if (matched_ref != types_.end() && matched_ref->second.declaration->is_private
        && module_key(matched_ref->second.file_index) != module_key(current_file_)) {
        report(current_file_, "private type cannot be referenced from another module",
            matched_type.span);
        return std::nullopt;
    }
    if (is_local_name(matched_type.name) || find_enum(matched_type) != &enum_type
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
        result.payload_type = substitute_payload(inspected, *variant->payload);
    return result;
}

void SemanticAnalyzer::check_return(const Stmt &statement)
{
    const auto expected
        = handler_result_type_.value_or(current_function_->return_type.value_or(unit_type()));
    if (!statement.expression) {
        if (!same_type(expected, unit_type())) {
            report(current_file_, "return expression is required");
        }
        return;
    }
    const auto actual = infer_expression(*statement.expression, &expected);
    if (actual.has_value() && actual->kind != TypeExpr::Kind::Never
        && !same_type(*actual, expected)) {
        report(current_file_, "return type does not match function result");
    }
}

void SemanticAnalyzer::check_switch(const Stmt &statement)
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

std::optional<TypeExpr> SemanticAnalyzer::infer_expression(
    const Expr &expression, const TypeExpr *expected)
{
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
                expression_types_.insert_or_assign(&expression, type);
                boolean_constants_.insert_or_assign(&expression, *value);
                return type;
            }
        }
    }
    if (auto constant = integer_constant(expression); constant.has_value()) {
        auto type = expected != nullptr && is_integer_type(*expected)
            ? *expected
            : builtin_type(default_integer_type_, default_integer_type_->name);
        const auto *primitive = core_primitive(*declaration_for(resolve_alias(type)));
        const auto bits = primitive->layout.pointer_sized ? 64U : *primitive->layout.scalar_bits;
        const bool valid = *primitive->layout.scalar_signed
            ? constant->isSignedIntN(bits)
            : !constant->isNegative() && constant->isIntN(bits);
        if (!valid)
            report(current_file_, "integer constant is out of range for `" + type.name + "`",
                expression.span);
        expression_types_.insert_or_assign(&expression, type);
        integer_constants_.insert_or_assign(&expression, llvm::toString(*constant, 10, true));
        return type;
    }
    std::optional<TypeExpr> result;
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
            if (resolved.kind == TypeExpr::Kind::Pointer) {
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
        if (expression.constructed_type.has_value()) {
            report(
                current_file_, "slice conversion requires a pointer and a length", expression.span);
        } else {
            result = infer_name(expression.value);
        }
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
        result = infer_handle(expression);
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
            if (found != expression_types_.end() && found->second.kind == TypeExpr::Kind::Never
                && (!logical || index == 0)) {
                has_never_child = true;
                break;
            }
        }
        if (has_never_child) {
            result = never_type();
        }
    }
    if (result.has_value()) {
        const auto normalize = [&](TypeExpr &type, const auto &self) -> void {
            if (type.kind == TypeExpr::Kind::Named) {
                const auto *declaration = declaration_for(type);
                if (declaration != nullptr) {
                    type.declaration = declaration;
                    type.name = declaration->name;
                } else if (type.effect_declaration != nullptr) {
                    type.name = type.effect_declaration->name;
                }
            } else if (type.kind == TypeExpr::Kind::Pointer && !type.name.empty()) {
                auto pointee = named_type(type.name);
                pointee.arguments = type.arguments;
                pointee.span = type.span;
                const auto *declaration = declaration_for(pointee);
                if (declaration != nullptr) {
                    type.name = declaration->name;
                    pointee.declaration = declaration;
                }
                for (auto &argument : type.arguments)
                    self(argument, self);
                return;
            }
            for (auto &argument : type.arguments)
                self(argument, self);
        };
        normalize(*result, normalize);
        expression_types_.insert_or_assign(&expression, *result);
    }
    return result;
}

std::optional<TypeExpr> SemanticAnalyzer::infer_handle(const Expr &expression)
{
    HandlerScope scope;
    scope.expression = &expression;
    for (const auto &entry : expression.handlers) {
        const auto type = infer_expression(*entry);
        if (type.has_value())
            scope.entries.push_back({ entry.get(), *type });
    }
    handler_scopes_.push_back(std::move(scope));

    std::optional<TypeExpr> result;
    if (!expression.children.empty()) {
        result = infer_expression(*expression.children.front());
    } else {
        scopes_.emplace_back();
        check_block(expression.body, false);
        result = unit_type();
        if (!expression.body.empty() && expression.body.back()->kind == Stmt::Kind::Expression) {
            const auto found = expression_types_.find(expression.body.back()->expression.get());
            if (found != expression_types_.end())
                result = found->second;
        }
        scopes_.pop_back();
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
                    add_local(handler.receiver->name, handler.receiver->type);
                for (const auto &parameter : handler.parameters)
                    add_local(parameter.name, parameter.type);
                handler_result_type_ = *result;
                resume_argument_type_ = operation.return_type.has_value()
                    ? substitute(*operation.return_type, selected.declaration->parameters,
                          selected.effect.arguments)
                    : unit_type();
                loop_depth_ = 0;
                disabled_handlers_.emplace_back(&expression, type_key(selected.effect));
                check_block(handler.body, false);
                const auto resume_flow = analyze_resumes(handler.body, 1U, expression_types_);
                const auto exits = resume_flow.normal | resume_flow.breaks | resume_flow.continues
                    | resume_flow.returns;
                if (exits & 4U)
                    report(current_file_, "handler may resume a continuation more than once",
                        handler.span);
                if (exits & 1U)
                    report(current_file_, "handler may complete without resuming its continuation",
                        handler.span);
                if (block_can_fall_through(handler.body)) {
                    auto body_result = unit_type();
                    if (!handler.body.empty()
                        && handler.body.back()->kind == Stmt::Kind::Expression) {
                        const auto body_type
                            = expression_types_.find(handler.body.back()->expression.get());
                        if (body_type != expression_types_.end())
                            body_result = body_type->second;
                    }
                    if (!same_type(body_result, *result))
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

std::optional<TypeExpr> SemanticAnalyzer::infer_resume(const Expr &expression)
{
    if (!handler_result_type_.has_value() || !resume_argument_type_.has_value()) {
        report(current_file_, "resume is only valid in a handler", expression.span);
        return std::nullopt;
    }
    const bool requires_argument = resume_argument_type_->kind != TypeExpr::Kind::Unit;
    if (expression.children.size() != (requires_argument ? 1U : 0U)) {
        report(current_file_,
            requires_argument ? "resume requires an operation result"
                              : "resume for a unit operation takes no argument",
            expression.span);
    }
    if (!expression.children.empty()) {
        const auto actual = infer_expression(*expression.children.front(), &*resume_argument_type_);
        if (actual.has_value() && !same_type(*actual, *resume_argument_type_))
            report(current_file_, "resume argument type does not match operation result",
                expression.children.front()->span);
    }
    return *handler_result_type_;
}

std::optional<TypeExpr> SemanticAnalyzer::infer_name(const std::string &name)
{
    for (auto scope = scopes_.rbegin(); scope != scopes_.rend(); ++scope) {
        const auto found = scope->find(name);
        if (found != scope->end()) {
            return found->second;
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

bool SemanticAnalyzer::is_local_name(const std::string &name) const
{
    return std::ranges::any_of(scopes_, [&](const auto &scope) { return scope.contains(name); });
}

[[nodiscard]] bool SemanticAnalyzer::is_location(const Expr &expression) const
{
    return expression.kind == Expr::Kind::Name
        || (expression.kind == Expr::Kind::Selector
            && !enum_variant_expressions_.contains(&expression))
        || expression.kind == Expr::Kind::Index
        || (expression.kind == Expr::Kind::Unary && expression.value == "*");
}

[[nodiscard]] bool SemanticAnalyzer::is_conversion_name(const std::string &name) const
{
    const auto *reference = type_ref(named_type(name));
    if (reference == nullptr) {
        return false;
    }
    const auto kind = reference->declaration->kind;
    return kind == TypeDecl::Kind::Alias || kind == TypeDecl::Kind::NewType;
}

[[nodiscard]] const TypeDecl *SemanticAnalyzer::declaration_for(const TypeExpr &type) const
{
    if (type.kind != TypeExpr::Kind::Named)
        return nullptr;
    if (type.declaration != nullptr)
        return type.declaration;
    const auto *reference = type_ref(type);
    return reference == nullptr ? nullptr : reference->declaration;
}

[[nodiscard]] const TypeDecl *SemanticAnalyzer::scalar_family(const TypeExpr &type) const
{
    const auto *declaration = declaration_for(resolve_alias(type));
    if (declaration == nullptr)
        return nullptr;
    return scalar_types_.contains(declaration) ? declaration : nullptr;
}

[[nodiscard]] bool SemanticAnalyzer::is_scalar_value(
    const TypeExpr &type, const TypeDecl *kind) const
{
    return scalar_family(type) == kind;
}

[[nodiscard]] bool SemanticAnalyzer::is_integer_type(const TypeExpr &type) const
{
    const auto *declaration = declaration_for(resolve_alias(type));
    const auto *primitive = declaration == nullptr ? nullptr : core_primitive(*declaration);
    return primitive != nullptr && primitive->layout.scalar_signed.has_value()
        && !primitive->boolean;
}

[[nodiscard]] bool SemanticAnalyzer::method_satisfies(const TypeExpr &type,
    const InterfaceMethod &method, const TypeExpr &interface_type,
    std::unordered_set<std::string> &active) const
{
    static_cast<void>(interface_type);
    static_cast<void>(active);
    if (type.kind == TypeExpr::Kind::Pointer)
        return false;
    const auto found = methods_.find(method_key(type, method.name));
    if (found == methods_.end())
        return false;
    const auto &candidate = *found->second.declaration;
    if (candidate.is_private && module_key(found->second.file_index) != module_key(current_file_))
        return false;
    if (candidate.parameters.size() != method.parameters.size())
        return false;
    for (std::size_t index = 0; index < method.parameters.size(); ++index) {
        const auto candidate_type = substitute(
            candidate.parameters[index].type, candidate.type_parameters, type.arguments);
        if (candidate.parameters[index].variadic != method.parameters[index].variadic
            || !same_type(candidate_type, method.parameters[index].type))
            return false;
    }
    const auto candidate_return = substitute(
        candidate.return_type.value_or(unit_type()), candidate.type_parameters, type.arguments);
    const auto method_return = method.return_type.value_or(unit_type());
    return same_type(candidate_return, method_return);
}

[[nodiscard]] bool SemanticAnalyzer::satisfies_interface(
    const TypeExpr &type, const TypeExpr &constraint, std::unordered_set<std::string> &active) const
{
    if (constraint.kind != TypeExpr::Kind::Named)
        return false;
    const auto found = types_.find(symbol_key(constraint.name, current_file_));
    if (found == types_.end() || found->second.declaration->kind != TypeDecl::Kind::Interface) {
        return false;
    }
    const auto key = type_key(type) + ":" + type_key(constraint);
    if (!active.insert(key).second)
        return true;
    const auto &declaration = *found->second.declaration;
    if (constraint.arguments.size() != declaration.parameters.size())
        return false;
    for (std::size_t index = 0; index < declaration.parameters.size(); ++index) {
        const auto &parameter_constraint = declaration.parameter_constraints[index];
        if (parameter_constraint.has_value()) {
            auto substituted
                = substitute(*parameter_constraint, declaration.parameters, constraint.arguments);
            if (!satisfies_interface(constraint.arguments[index], substituted, active))
                return false;
        }
    }
    for (const auto &method : declaration.interface_methods) {
        InterfaceMethod substituted = method;
        for (auto &parameter : substituted.parameters) {
            parameter.type
                = substitute(parameter.type, declaration.parameters, constraint.arguments);
        }
        if (substituted.return_type.has_value()) {
            substituted.return_type = substitute(
                *substituted.return_type, declaration.parameters, constraint.arguments);
        }
        if (!method_satisfies(type, substituted, constraint, active))
            return false;
    }
    for (const auto &embedded : declaration.embedded_interfaces) {
        auto substituted = substitute(embedded, declaration.parameters, constraint.arguments);
        if (!satisfies_interface(type, substituted, active))
            return false;
    }
    return true;
}

[[nodiscard]] std::size_t SemanticAnalyzer::type_decl_file(const TypeDecl &declaration) const
{
    for (const auto &[name, reference] : types_) {
        static_cast<void>(name);
        if (reference.declaration == &declaration) {
            return reference.file_index;
        }
    }
    return current_file_;
}

std::optional<TypeExpr> SemanticAnalyzer::infer_selector(
    const Expr &expression, const TypeExpr *expected)
{
    if (expression.children.size() != 1) {
        report(current_file_, "invalid selector expression");
        return std::nullopt;
    }
    const auto &base = *expression.children.front();
    std::string enum_name;
    std::vector<TypeExpr> enum_arguments;
    if (base.kind == Expr::Kind::Name && !is_local_name(base.value)) {
        enum_name = base.value;
        enum_arguments = base.type_arguments;
    } else if (base.kind == Expr::Kind::Selector && base.children.size() == 1
        && base.children.front()->kind == Expr::Kind::Name
        && !is_local_name(base.children.front()->value)) {
        enum_name = base.children.front()->value + "." + base.value;
        enum_arguments = base.type_arguments;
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

std::optional<TypeExpr> SemanticAnalyzer::infer_struct_literal(const Expr &expression)
{
    const auto type_ref = types_.find(symbol_key(expression.value, current_file_));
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
        const auto actual = infer_expression(*expression.children[index], &field->type);
        if (actual.has_value() && !same_type(*actual, field->type)) {
            report(current_file_, "structure field type does not match",
                expression.children[index]->span);
        }
    }
    if (seen.size() != fields.size()) {
        report(current_file_, "structure literal must initialize every field", expression.span);
    }
    return builtin_type(type_ref->second.declaration, expression.value);
}

std::optional<TypeExpr> SemanticAnalyzer::infer_unary(const Expr &expression)
{
    const auto child = infer_expression(*expression.children.front());
    if (!child.has_value()) {
        return std::nullopt;
    }
    if (child->kind == TypeExpr::Kind::Never) {
        return never_type();
    }
    if (expression.value == "-") {
        if (!is_integer_type(*child))
            report(current_file_, "unary `-` requires an integer");
        return *child;
    }
    if (expression.value == "~") {
        if (!is_integer_type(*child))
            report(current_file_, "unary `~` requires an integer");
        return *child;
    }
    if (expression.value == "!") {
        if (!is_scalar_value(*child, bool_type_)) {
            report(current_file_, "unary `!` requires `bool`");
        }
        return builtin_type(bool_type_, bool_type_->name);
    }
    if (expression.value == "&") {
        const auto &operand = *expression.children.front();
        if ((!is_location(operand) && operand.kind != Expr::Kind::StructLiteral)
            || child->kind == TypeExpr::Kind::Never) {
            report(current_file_, "address-of requires an addressable location");
            return std::nullopt;
        }
        auto pointer = *child;
        pointer.kind = TypeExpr::Kind::Pointer;
        if (child->kind != TypeExpr::Kind::Named) {
            pointer.name.clear();
            pointer.arguments.clear();
            pointer.arguments.push_back(*child);
        }
        return pointer;
    }
    if (expression.value == "*") {
        if (child->kind != TypeExpr::Kind::Pointer) {
            report(current_file_, "dereference requires a pointer");
            return std::nullopt;
        }
        if (child->name.empty() && child->arguments.size() == 1)
            return child->arguments.front();
        auto result = *child;
        result.kind = TypeExpr::Kind::Named;
        return result;
    }
    report(current_file_, "unknown unary operator");
    return std::nullopt;
}

std::optional<TypeExpr> SemanticAnalyzer::infer_binary(const Expr &expression)
{
    if (expression.value == "==" || expression.value == "!=") {
        const auto &left_expression = *expression.children[0];
        const auto &right_expression = *expression.children[1];
        if (left_expression.kind == Expr::Kind::Null && right_expression.kind != Expr::Kind::Null) {
            const auto right = infer_expression(right_expression);
            const auto left
                = right.has_value() && resolve_alias(*right).kind == TypeExpr::Kind::Pointer
                ? infer_expression(left_expression, &*right)
                : infer_expression(left_expression);
            if (!left.has_value() || !right.has_value())
                return std::nullopt;
            if (!same_type(*left, *right))
                report(current_file_, "equality operands must have the same type");
            return builtin_type(bool_type_, bool_type_->name);
        }
        if (right_expression.kind == Expr::Kind::Null && left_expression.kind != Expr::Kind::Null) {
            const auto left = infer_expression(left_expression);
            const auto right
                = left.has_value() && resolve_alias(*left).kind == TypeExpr::Kind::Pointer
                ? infer_expression(right_expression, &*left)
                : infer_expression(right_expression);
            if (!left.has_value() || !right.has_value())
                return std::nullopt;
            if (!same_type(*left, *right))
                report(current_file_, "equality operands must have the same type");
            return builtin_type(bool_type_, bool_type_->name);
        }
    }
    const bool left_constant = integer_constant(*expression.children[0]).has_value();
    const bool right_constant = integer_constant(*expression.children[1]).has_value();
    std::optional<TypeExpr> left;
    std::optional<TypeExpr> right;
    if (left_constant && !right_constant) {
        right = infer_expression(*expression.children[1]);
        left = infer_expression(*expression.children[0],
            right.has_value() && is_integer_type(*right) ? &*right : nullptr);
    } else {
        left = infer_expression(*expression.children[0]);
        right = infer_expression(*expression.children[1],
            left.has_value() && right_constant && is_integer_type(*left) && expression.value != "<<"
                    && expression.value != ">>"
                ? &*left
                : nullptr);
    }
    if (!left.has_value() || !right.has_value()) {
        return std::nullopt;
    }
    if (expression.value == "&&" || expression.value == "||") {
        if ((left->kind != TypeExpr::Kind::Never && !is_scalar_value(*left, bool_type_))
            || (right->kind != TypeExpr::Kind::Never && !is_scalar_value(*right, bool_type_))) {
            report(current_file_, "logical operators require `bool` operands");
        }
        return builtin_type(bool_type_, bool_type_->name);
    }
    if (expression.value == "+" || expression.value == "-" || expression.value == "*"
        || expression.value == "/" || expression.value == "%" || expression.value == "&"
        || expression.value == "|" || expression.value == "^") {
        if (!is_integer_type(*left) || !is_integer_type(*right) || !same_type(*left, *right))
            report(current_file_, "arithmetic operands must have the same integer type");
        return *left;
    }
    if (expression.value == "<<" || expression.value == ">>") {
        if (!is_integer_type(*left) || !is_integer_type(*right))
            report(current_file_, "shift operands must be integers");
        if (const auto count = integer_constant(*expression.children[1]);
            count.has_value() && count->isNegative())
            report(current_file_, "shift count cannot be negative");
        return *left;
    }
    if (expression.value == "==" || expression.value == "!=") {
        if (!same_type(*left, *right)) {
            report(current_file_, "equality operands must have the same type");
        } else if (left->kind == TypeExpr::Kind::Slice) {
            report(current_file_, "slice equality is not supported");
        }
        return builtin_type(bool_type_, bool_type_->name);
    }
    if (expression.value == "<" || expression.value == "<=" || expression.value == ">"
        || expression.value == ">=") {
        if (!is_integer_type(*left) || !is_integer_type(*right) || !same_type(*left, *right))
            report(current_file_, "ordering operands must have the same integer type");
        return builtin_type(bool_type_, bool_type_->name);
    }
    report(current_file_, "unknown binary operator");
    return std::nullopt;
}

std::optional<TypeExpr> SemanticAnalyzer::infer_call(
    const Expr &expression, const TypeExpr *expected)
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
        validate_type(*type_argument, current_file_,
            current_function_ == nullptr ? std::vector<std::string> { }
                                         : current_function_->type_parameters);
        expression_type_arguments_[&expression] = { *type_argument };
        const auto usize = types_.find("usize");
        return usize == types_.end()
            ? std::optional<TypeExpr> { named_type("usize") }
            : std::optional<TypeExpr> { builtin_type(usize->second.declaration, "usize") };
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
            return callee.type_arguments.front();
        }
        const auto source = infer_expression(*arguments.front());
        if (source.has_value() && resolve_alias(*source).kind != TypeExpr::Kind::Pointer)
            report(
                current_file_, "`ptr_cast` requires a pointer argument", arguments.front()->span);
        return callee.type_arguments.front();
    }

    if (callee.constructed_type.has_value()) {
        const auto &target = *callee.constructed_type;
        if (target.kind != TypeExpr::Kind::Slice || target.arguments.size() != 1) {
            report(current_file_, "invalid explicit conversion target");
            return std::nullopt;
        }
        if (arguments.size() != 2) {
            report(current_file_, "slice conversion requires a pointer and a length");
            for (const auto *argument : arguments)
                infer_expression(*argument);
            return target;
        }
        TypeExpr pointer;
        pointer.kind = TypeExpr::Kind::Pointer;
        const auto &element = target.arguments.front();
        if (element.kind == TypeExpr::Kind::Named) {
            pointer.name = element.name;
            pointer.arguments = element.arguments;
        } else {
            pointer.arguments.push_back(element);
        }
        const auto actual_pointer = infer_expression(*arguments[0], &pointer);
        const auto usize = types_.find("usize");
        const auto expected_length = usize == types_.end()
            ? named_type("usize")
            : builtin_type(usize->second.declaration, "usize");
        const auto actual_length = infer_expression(*arguments[1], &expected_length);
        if (actual_pointer.has_value() && !same_type(*actual_pointer, pointer))
            report(current_file_, "slice conversion requires a pointer to its element type",
                arguments[0]->span);
        if (actual_length.has_value() && !same_type(*actual_length, expected_length))
            report(current_file_, "slice conversion length must have type `usize`",
                arguments[1]->span);
        return target;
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
            auto type_arguments = callee.type_arguments;
            if (type_arguments.empty() && !function->second.declaration->type_parameters.empty()) {
                type_arguments.resize(function->second.declaration->type_parameters.size());
                for (std::size_t index = 0; index
                    < std::min(arguments.size(), function->second.declaration->parameters.size());
                    ++index) {
                    const auto actual = infer_expression(*arguments[index]);
                    if (actual.has_value()) {
                        auto pattern = function->second.declaration->parameters[index].type;
                        const auto &inferred_actual = *actual;
                        infer_type_arguments(pattern, inferred_actual,
                            function->second.declaration->type_parameters, type_arguments);
                    }
                }
                if (std::ranges::any_of(type_arguments, [](const auto &type) {
                        return type.kind == TypeExpr::Kind::Named && type.name.empty()
                            && type.arguments.empty();
                    })) {
                    report(current_file_, "cannot infer function type arguments");
                    type_arguments.clear();
                }
            }
            if (!callee.type_arguments.empty()) {
                for (const auto &type_argument : type_arguments)
                    validate_type(type_argument, current_file_,
                        current_function_ == nullptr ? std::vector<std::string> { }
                                                     : current_function_->type_parameters);
            }
            const auto result
                = check_function_call(*function->second.declaration, arguments, type_arguments);
            if (type_arguments.size() == function->second.declaration->type_parameters.size()) {
                expression_type_arguments_[&expression] = type_arguments;
            }
            if (function->second.declaration->uses.has_value()
                && type_arguments.size() == function->second.declaration->type_parameters.size()) {
                for (const auto &effect : *function->second.declaration->uses)
                    require_effect(substitute(effect, function->second.declaration->type_parameters,
                                       type_arguments),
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
        if (argument->kind == TypeExpr::Kind::Never)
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
            if (actual.has_value() && actual->kind != TypeExpr::Kind::Never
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
                auto instantiated
                    = named_type_with_arguments(declaration.name, base.type_arguments);
                instantiated.effect_declaration = &declaration;
                effect_calls_[&expression] = instantiated;
                check_argument_count(arguments, operation->parameters.size());
                for (std::size_t index = 0;
                    index < std::min(arguments.size(), operation->parameters.size()); ++index) {
                    const auto parameter = substitute(operation->parameters[index].type,
                        declaration.parameters, base.type_arguments);
                    const auto actual = infer_expression(*arguments[index], &parameter);
                    if (actual.has_value() && !same_type(*actual, parameter))
                        report(current_file_, "effect operation argument type does not match",
                            arguments[index]->span);
                }
                require_effect(instantiated, expression.span);
                return operation->return_type.has_value()
                    ? substitute(
                          *operation->return_type, declaration.parameters, base.type_arguments)
                    : unit_type();
            }
        }
        std::string enum_name;
        std::vector<TypeExpr> enum_arguments;
        if (base.kind == Expr::Kind::Name && !is_local_name(base.value)) {
            enum_name = base.value;
            enum_arguments = base.type_arguments;
        } else if (base.kind == Expr::Kind::Selector && base.children.size() == 1
            && base.children.front()->kind == Expr::Kind::Name
            && !is_local_name(base.children.front()->value)) {
            enum_name = base.children.front()->value + "." + base.value;
            enum_arguments = base.type_arguments;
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
                            require_effect(
                                substitute(effect, method->second.declaration->type_parameters,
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
                auto type_arguments = callee.type_arguments;
                if (type_arguments.empty()
                    && !function->second.declaration->type_parameters.empty()) {
                    type_arguments.resize(function->second.declaration->type_parameters.size());
                    for (std::size_t index = 0;
                        index < std::min(
                            arguments.size(), function->second.declaration->parameters.size());
                        ++index) {
                        const auto actual = infer_expression(*arguments[index]);
                        if (actual.has_value()) {
                            auto pattern = function->second.declaration->parameters[index].type;
                            infer_type_arguments(pattern, *actual,
                                function->second.declaration->type_parameters, type_arguments);
                        }
                    }
                    if (std::ranges::any_of(type_arguments, [](const auto &type) {
                            return type.kind == TypeExpr::Kind::Named && type.name.empty()
                                && type.arguments.empty();
                        })) {
                        report(
                            current_file_, "cannot infer function type arguments", expression.span);
                        type_arguments.clear();
                    }
                }
                for (const auto &type_argument : type_arguments)
                    validate_type(type_argument, current_file_,
                        current_function_ == nullptr ? std::vector<std::string> { }
                                                     : current_function_->type_parameters);
                const auto result
                    = check_function_call(*function->second.declaration, arguments, type_arguments);
                if (type_arguments.size() == function->second.declaration->type_parameters.size())
                    expression_type_arguments_[&expression] = type_arguments;
                if (function->second.declaration->uses.has_value()
                    && type_arguments.size()
                        == function->second.declaration->type_parameters.size()) {
                    for (const auto &effect : *function->second.declaration->uses)
                        require_effect(
                            substitute(effect, function->second.declaration->type_parameters,
                                type_arguments),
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
                const auto type_arguments = receiver->arguments;
                expression_type_arguments_[&expression] = type_arguments;
                if (method_decl.uses.has_value())
                    for (const auto &effect : *method_decl.uses)
                        require_effect(
                            substitute(effect, method_decl.type_parameters, type_arguments),
                            expression.span);
                if (method_decl.parameters.empty()) {
                    report(current_file_, "value method call requires a first parameter",
                        expression.span);
                    return std::nullopt;
                }
                const auto first = substitute(method_decl.parameters.front().type,
                    method_decl.type_parameters, type_arguments);
                auto pointee = named_type_with_arguments(first.name, first.arguments);
                pointee.declaration = first.declaration;
                const bool address = first.kind == TypeExpr::Kind::Pointer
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

bool SemanticAnalyzer::implements_effect(const TypeExpr &provider, const EffectDecl &effect,
    const std::vector<TypeExpr> &arguments) const
{
    for (const auto &operation : effect.operations) {
        const auto found = handlers_.find(method_key(provider, operation.name));
        if (found == handlers_.end())
            return false;
        const auto &method = *found->second.declaration;
        if (!method.receiver.has_value() || !same_receiver(method.receiver->type, provider)
            || method.parameters.size() != operation.parameters.size())
            return false;
        for (std::size_t index = 0; index < operation.parameters.size(); ++index) {
            const auto expected
                = substitute(operation.parameters[index].type, effect.parameters, arguments);
            if (!same_type(method.parameters[index].type, expected))
                return false;
        }
    }
    return true;
}

std::optional<SemanticAnalyzer::HandlerSelection> SemanticAnalyzer::select_handler(
    const TypeExpr &effect, SourceSpan span)
{
    const auto found = effects_.find(symbol_key(effect.name, current_file_));
    const auto *declaration = effect.effect_declaration != nullptr
        ? effect.effect_declaration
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

void SemanticAnalyzer::require_effect(const TypeExpr &effect, SourceSpan span)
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
        effect_types_.insert_or_assign(type_key(effect), effect);
    }
}

std::optional<TypeExpr> SemanticAnalyzer::infer_field(const Expr &expression)
{
    auto base = infer_expression(*expression.children.front());
    if (!base.has_value()) {
        return std::nullopt;
    }
    if (base->kind == TypeExpr::Kind::Never) {
        return never_type();
    }
    while (true) {
        const auto normalized = resolve_alias(*base);
        if (normalized.kind != TypeExpr::Kind::Pointer)
            break;
        if (normalized.name.empty() && normalized.arguments.size() == 1) {
            base = normalized.arguments.front();
        } else {
            TypeExpr pointee = normalized;
            pointee.kind = TypeExpr::Kind::Named;
            base = std::move(pointee);
        }
    }
    if (base->kind == TypeExpr::Kind::Slice) {
        if (expression.value == "len") {
            const auto found = types_.find("usize");
            return found == types_.end() ? named_type("usize")
                                         : builtin_type(found->second.declaration, "usize");
        }
        if (expression.value == "ptr") {
            TypeExpr pointer;
            pointer.kind = TypeExpr::Kind::Pointer;
            const auto &element = base->arguments.front();
            if (element.kind == TypeExpr::Kind::Named) {
                pointer.name = element.name;
                pointer.arguments = element.arguments;
            } else {
                pointer.arguments.push_back(element);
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
    return field->type;
}

std::optional<TypeExpr> SemanticAnalyzer::infer_index(const Expr &expression)
{
    if (expression.children.size() != 2) {
        report(current_file_, "invalid slice index expression", expression.span);
        return std::nullopt;
    }
    const auto base = infer_expression(*expression.children.front());
    const auto index = infer_expression(*expression.children.back());
    if (!base.has_value() || !index.has_value())
        return std::nullopt;
    if (base->kind != TypeExpr::Kind::Slice || base->arguments.size() != 1) {
        report(current_file_, "indexing requires a slice", expression.span);
        return std::nullopt;
    }
    if (!is_integer_type(*index))
        report(current_file_, "slice index must be an integer", expression.children.back()->span);
    return base->arguments.front();
}

std::optional<TypeExpr> SemanticAnalyzer::check_function_call(const FuncDecl &function,
    const std::vector<const Expr *> &arguments, const std::vector<TypeExpr> &type_arguments,
    std::optional<std::pair<const Expr *, TypeExpr>> implicit_first)
{
    if (type_arguments.size() != function.type_parameters.size()) {
        if (!function.type_parameters.empty())
            report(current_file_, "wrong number of function type arguments");
    }
    if (type_arguments.size() == function.type_parameters.size()) {
        for (std::size_t index = 0; index < function.type_parameter_constraints.size(); ++index) {
            if (!function.type_parameter_constraints[index].has_value())
                continue;
            auto constraint = substitute(*function.type_parameter_constraints[index],
                function.type_parameters, type_arguments);
            std::unordered_set<std::string> active;
            if (!satisfies_interface(type_arguments[index], constraint, active)) {
                report(current_file_,
                    "function type argument does not satisfy its interface constraint",
                    type_arguments[index].span);
            }
        }
    }
    std::vector<TypeExpr> parameter_types;
    parameter_types.reserve(function.parameters.size());
    for (const auto &parameter : function.parameters) {
        parameter_types.push_back(
            substitute(parameter.type, function.type_parameters, type_arguments));
    }
    check_argument_count(arguments,
        function.parameters.size() - static_cast<std::size_t>(implicit_first.has_value()));
    const auto count
        = std::min(arguments.size() + static_cast<std::size_t>(implicit_first.has_value()),
            parameter_types.size());
    const auto type_text = [&](const TypeExpr &type, const auto &self) -> std::string {
        switch (type.kind) {
        case TypeExpr::Kind::Unit:
            return "()";
        case TypeExpr::Kind::Never:
            return "Never";
        case TypeExpr::Kind::Slice:
            return type.arguments.empty() ? "[]<?>" : "[]" + self(type.arguments.front(), self);
        case TypeExpr::Kind::Pointer:
            if (type.name.empty() && type.arguments.size() == 1)
                return "*" + self(type.arguments.front(), self);
            break;
        case TypeExpr::Kind::Named:
            break;
        }
        std::string result = type.kind == TypeExpr::Kind::Pointer ? "*" + type.name : type.name;
        if (!type.arguments.empty()) {
            result += '[';
            for (std::size_t index = 0; index < type.arguments.size(); ++index) {
                if (index != 0)
                    result += ", ";
                result += self(type.arguments[index], self);
            }
            result += ']';
        }
        return result;
    };
    for (std::size_t index = 0; index < count; ++index) {
        const auto &parameter = parameter_types[index];
        const auto *argument = implicit_first.has_value() && index == 0
            ? implicit_first->first
            : arguments[index - static_cast<std::size_t>(implicit_first.has_value())];
        const auto actual = implicit_first.has_value() && index == 0
            ? std::optional<TypeExpr> { implicit_first->second }
            : infer_expression(*argument, &parameter);
        if (!actual.has_value())
            continue;
        if (!same_type(*actual, parameter)) {
            const auto expected_text = type_text(parameter, type_text);
            const auto actual_text = type_text(*actual, type_text);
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
    return function.return_type.has_value()
        ? substitute(*function.return_type, function.type_parameters, type_arguments)
        : unit_type();
}

bool SemanticAnalyzer::check_argument_count(
    const std::vector<const Expr *> &arguments, std::size_t expected)
{
    if (arguments.size() == expected)
        return true;
    report(current_file_, "wrong number of arguments");
    return false;
}

std::optional<TypeExpr> SemanticAnalyzer::check_variant_call(const VariantRef &reference,
    const std::vector<TypeExpr> &type_arguments, const std::vector<const Expr *> &arguments,
    const TypeExpr *expected)
{
    const auto &variant = *reference.variant;
    const auto &declaration = *reference.enum_declaration;
    std::vector<TypeExpr> resolved_arguments = type_arguments;
    const auto normalized_expected = expected == nullptr ? TypeExpr { } : resolve_alias(*expected);
    const auto *expected_reference = expected == nullptr ? nullptr : type_ref(normalized_expected);
    const auto *expected_declaration
        = expected_reference == nullptr ? nullptr : expected_reference->declaration;
    if (resolved_arguments.empty() && expected != nullptr
        && normalized_expected.kind == TypeExpr::Kind::Named && expected_declaration == &declaration
        && normalized_expected.arguments.size() == declaration.parameters.size()) {
        resolved_arguments = normalized_expected.arguments;
    }
    if (resolved_arguments.empty() && !declaration.parameters.empty() && variant.payload.has_value()
        && arguments.size() == 1) {
        const auto actual = infer_expression(*arguments.front());
        if (actual.has_value()) {
            resolved_arguments.resize(declaration.parameters.size());
            if (!infer_type_arguments(
                    *variant.payload, *actual, declaration.parameters, resolved_arguments)) {
                resolved_arguments.clear();
            }
        }
    }
    if (resolved_arguments.size() != declaration.parameters.size()
        || std::ranges::any_of(resolved_arguments, [](const TypeExpr &argument) {
               return argument.kind == TypeExpr::Kind::Named && argument.name.empty()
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
            const auto payload_type = substitute_payload(enum_type, *variant.payload);
            const auto actual = infer_expression(*arguments.front(), &payload_type);
            if (actual.has_value() && !same_type(*actual, payload_type)) {
                report(current_file_, "variant payload type does not match");
            }
        }
    } else if (!arguments.empty()) {
        report(current_file_, "variant constructor does not accept a payload");
    }
    return enum_type;
}

bool SemanticAnalyzer::same_receiver(const TypeExpr &receiver, const TypeExpr &value) const
{
    if (receiver.kind != value.kind)
        return false;
    const auto *left = declaration_for(receiver);
    const auto *right = declaration_for(value);
    if (left != nullptr || right != nullptr)
        return left == right;
    return receiver_base_name(receiver) == receiver_base_name(value);
}

[[nodiscard]] const TypeDecl *SemanticAnalyzer::find_structure(const TypeExpr &type) const
{
    const auto *reference = type_ref(type);
    if (reference == nullptr
        || representation_kind(*reference->declaration) != TypeDecl::Kind::Struct) {
        return nullptr;
    }
    return &representation_decl(*reference->declaration);
}

[[nodiscard]] const TypeDecl *SemanticAnalyzer::find_enum(const TypeExpr &type) const
{
    const auto normalized = resolve_alias(type);
    if (normalized.kind != TypeExpr::Kind::Named) {
        return nullptr;
    }
    const auto *reference = type_ref(normalized);
    if (reference == nullptr
        || representation_kind(*reference->declaration) != TypeDecl::Kind::Enum) {
        return nullptr;
    }
    return &representation_decl(*reference->declaration);
}

[[nodiscard]] const VariantDecl *SemanticAnalyzer::find_variant(
    const TypeDecl &enum_type, std::string_view name) const
{
    const auto found = std::find_if(enum_type.variants.begin(), enum_type.variants.end(),
        [&](const auto &variant) { return variant.name == name; });
    return found == enum_type.variants.end() ? nullptr : &*found;
}

[[nodiscard]] TypeExpr SemanticAnalyzer::named_type_with_arguments(
    const std::string &name, const std::vector<TypeExpr> &arguments) const
{
    const auto *reference = type_ref(named_type(name));
    TypeExpr type
        = reference == nullptr ? named_type(name) : builtin_type(reference->declaration, name);
    type.arguments = arguments;
    return type;
}

[[nodiscard]] TypeExpr SemanticAnalyzer::substitute_payload(
    const TypeExpr &enum_type, const TypeExpr &payload) const
{
    const auto normalized = resolve_alias(enum_type);
    const auto *reference = type_ref(normalized);
    if (reference == nullptr) {
        return payload;
    }
    const auto &declaration = representation_decl(*reference->declaration);
    const auto &parameters = declaration.parameters;
    if (normalized.arguments.size() != parameters.size()) {
        return payload;
    }
    return substitute(payload, parameters, normalized.arguments);
}

bool SemanticAnalyzer::infer_type_arguments(const TypeExpr &pattern, const TypeExpr &actual,
    const std::vector<std::string> &parameters, std::vector<TypeExpr> &arguments) const
{
    if (pattern.kind == TypeExpr::Kind::Pointer && actual.kind == TypeExpr::Kind::Pointer
        && !pattern.name.empty() && pattern.arguments.empty()
        && std::find(parameters.begin(), parameters.end(), pattern.name) != parameters.end()) {
        TypeExpr pointee;
        if (actual.name.empty() && actual.arguments.size() == 1)
            pointee = actual.arguments.front();
        else {
            pointee.kind = TypeExpr::Kind::Named;
            pointee.name = actual.name;
            pointee.arguments = actual.arguments;
        }
        const auto index = static_cast<std::size_t>(
            std::find(parameters.begin(), parameters.end(), pattern.name) - parameters.begin());
        if (arguments[index].name.empty() && arguments[index].arguments.empty()) {
            arguments[index] = pointee;
            return true;
        }
        return same_type(arguments[index], pointee);
    }
    if (pattern.kind != TypeExpr::Kind::Named && pattern.kind == actual.kind
        && pattern.arguments.empty()) {
        const auto parameter = std::find(parameters.begin(), parameters.end(), pattern.name);
        if (parameter != parameters.end()) {
            const auto index = static_cast<std::size_t>(parameter - parameters.begin());
            TypeExpr pointee = actual;
            pointee.kind = TypeExpr::Kind::Named;
            if (arguments[index].name.empty()) {
                arguments[index] = std::move(pointee);
                return true;
            }
            return same_type(arguments[index], pointee);
        }
    }
    if (pattern.kind == TypeExpr::Kind::Named) {
        const auto parameter = std::find(parameters.begin(), parameters.end(), pattern.name);
        if (parameter != parameters.end() && pattern.arguments.empty()) {
            const auto index = static_cast<std::size_t>(parameter - parameters.begin());
            if (arguments[index].name.empty()) {
                arguments[index] = actual;
                return true;
            }
            return same_type(arguments[index], actual);
        }
    }
    if (pattern.kind != actual.kind || pattern.name != actual.name
        || pattern.arguments.size() != actual.arguments.size()) {
        return false;
    }
    for (std::size_t index = 0; index < pattern.arguments.size(); ++index) {
        if (!infer_type_arguments(
                pattern.arguments[index], actual.arguments[index], parameters, arguments)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] TypeExpr SemanticAnalyzer::substitute(const TypeExpr &type,
    const std::vector<std::string> &parameters, const std::vector<TypeExpr> &arguments) const
{
    if (type.kind == TypeExpr::Kind::Named) {
        const auto parameter = std::find(parameters.begin(), parameters.end(), type.name);
        if (parameter != parameters.end()) {
            return arguments[static_cast<std::size_t>(parameter - parameters.begin())];
        }
    }
    TypeExpr result = type;
    if (type.kind != TypeExpr::Kind::Named && type.arguments.empty()) {
        const auto parameter = std::find(parameters.begin(), parameters.end(), type.name);
        if (parameter != parameters.end()) {
            const auto index = static_cast<std::size_t>(parameter - parameters.begin());
            if (index < arguments.size()) {
                if (type.kind == TypeExpr::Kind::Pointer) {
                    result.name = arguments[index].kind == TypeExpr::Kind::Named
                        ? arguments[index].name
                        : std::string { };
                    result.arguments = arguments[index].kind == TypeExpr::Kind::Named
                        ? arguments[index].arguments
                        : std::vector<TypeExpr> { arguments[index] };
                } else {
                    result.name = arguments[index].name;
                    result.arguments = arguments[index].arguments;
                }
            }
        }
    }
    for (auto &argument : result.arguments) {
        argument = substitute(argument, parameters, arguments);
    }
    return result;
}

[[nodiscard]] TypeExpr SemanticAnalyzer::resolve_alias(const TypeExpr &type) const
{
    TypeExpr current = type;
    std::unordered_set<const TypeDecl *> seen;
    while (current.kind == TypeExpr::Kind::Named) {
        const auto *declaration = declaration_for(current);
        if (declaration == nullptr || !seen.insert(declaration).second) {
            break;
        }
        if (declaration->kind != TypeDecl::Kind::Alias || !declaration->underlying.has_value()) {
            break;
        }
        if (current.arguments.size() != declaration->parameters.size())
            break;
        current = substitute(*declaration->underlying, declaration->parameters, current.arguments);
    }
    return current;
}

[[nodiscard]] bool SemanticAnalyzer::same_type(const TypeExpr &left, const TypeExpr &right) const
{
    if (left.kind == TypeExpr::Kind::Never || right.kind == TypeExpr::Kind::Never) {
        return true;
    }
    const auto compare = [&](const TypeExpr &a, const TypeExpr &b, const auto &self) -> bool {
        if (a.kind != b.kind || a.arguments.size() != b.arguments.size())
            return false;
        if (a.kind == TypeExpr::Kind::Named) {
            const auto *a_declaration = declaration_for(a);
            const auto *b_declaration = declaration_for(b);
            if (a_declaration != nullptr || b_declaration != nullptr) {
                if (a_declaration != b_declaration)
                    return false;
            } else if (a.name != b.name) {
                return false;
            }
        } else if (a.kind == TypeExpr::Kind::Pointer && !a.name.empty()) {
            if (a.declaration != nullptr && b.declaration != nullptr) {
                if (a.declaration != b.declaration)
                    return false;
            } else if (a.name != b.name) {
                return false;
            }
        } else if (a.name != b.name) {
            return false;
        }
        for (std::size_t index = 0; index < a.arguments.size(); ++index) {
            if (!self(a.arguments[index], b.arguments[index], self))
                return false;
        }
        return true;
    };
    return compare(resolve_alias(left), resolve_alias(right), compare);
}

[[nodiscard]] std::string SemanticAnalyzer::type_key(const TypeExpr &type) const
{
    std::string key;
    switch (type.kind) {
    case TypeExpr::Kind::Unit:
        return "()";
    case TypeExpr::Kind::Never:
        return "!";
    case TypeExpr::Kind::Named:
        key = type.declaration != nullptr        ? type_declaration_key(type.declaration)
            : type.effect_declaration != nullptr ? "effect:" + type.effect_declaration->name
                                                 : type.name;
        break;
    case TypeExpr::Kind::Pointer:
        key = "*" + type.name;
        break;
    case TypeExpr::Kind::Slice:
        key = "[]";
        break;
    }
    if (!type.arguments.empty()) {
        key += '[';
        for (const auto &argument : type.arguments) {
            key += type_key(argument) + ",";
        }
        key += ']';
    }
    return key;
}

} // namespace ryo::compiler
