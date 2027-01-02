#include <format>
#include <limits>
#include <ranges>
#include <ryo/compiler/constant_expression.hpp>
#include <ryo/compiler/core.hpp>
#include <ryo/compiler/primitives.hpp>
#include <ryo/compiler/type_checker.hpp>

#include <ryo/compiler/limits.hpp>
#include <ryo/compiler/type_solver.hpp>

#include <algorithm>
#include <cassert>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace ryo::compiler {
namespace {

constexpr char self_type_name[] = "Self";

template<typename P>
const P *argument_parameter(const std::vector<P> &parameters, std::size_t index)
{
    if (index < parameters.size())
        return &parameters[index];
    return !parameters.empty() && parameters.back().variadic ? &parameters.back() : nullptr;
}

bool concrete_constant(
    const ConstantExpression &value, const HIRTypeTable &types, bool aggregate_component = false)
{
    if (value.kind == ConstantExpression::Kind::Invalid)
        return aggregate_component;
    if (value.kind == ConstantExpression::Kind::Aggregate) {
        const auto type_id = value.result_type.value_or(value.aggregate_type);
        if (type_id >= types.records.size())
            return false;
        const auto type = types.resolve_alias(type_id);
        const bool require_all_components = types.records[type].kind != HIRType::Kind::Array
            && (types.records[type].kind == HIRType::Kind::Tuple
                || types.records[type].declaration_kind == TypeDecl::Kind::Struct
                || types.records[type].declaration_kind == TypeDecl::Kind::Enum);
        return std::ranges::all_of(value.elements, [&](const auto &element) {
            return element
                && concrete_constant(*element, types, require_all_components ? false : true);
        });
    }
    if (value.kind == ConstantExpression::Kind::Contextual && value.left
        && value.left->kind == ConstantExpression::Kind::Aggregate)
        return concrete_constant(*value.left, types, aggregate_component);
    return evaluate(value).has_value();
}

struct SpanScope {
    SourceSpan &active;
    SourceSpan previous;
    ~SpanScope() { active = previous; }
};

[[nodiscard]] HIRType unit_type()
{
    HIRType result;
    result.kind = HIRType::Kind::Tuple;
    return result;
}

[[nodiscard]] HIRType never_type()
{
    HIRType result;
    result.kind = HIRType::Kind::Never;
    return result;
}

[[nodiscard]] HIRType named_type(std::string name)
{
    HIRType type;
    type.kind = HIRType::Kind::Named;
    type.name = std::move(name);
    return type;
}

[[nodiscard]] std::optional<TypeExpr> type_from_syntax(const Expr &expression)
{
    if (expression.kind == Expr::Kind::Call && expression.children.size() == 2
        && expression.children.front()->kind == Expr::Kind::Name
        && expression.children.front()->value == "typeof") {
        TypeExpr type;
        type.kind = TypeExpr::Kind::TypeOf;
        type.queried_expression = expression.children.back();
        if (const auto queried_type = type_from_syntax(*expression.children.back()))
            type.queried_type = std::make_shared<TypeExpr>(*queried_type);
        type.span = expression.span;
        return type;
    }
    if (expression.kind == Expr::Kind::TypeConstructor && expression.type_expression.has_value())
        return expression.type_expression;
    if (expression.kind == Expr::Kind::Name) {
        TypeExpr type;
        type.name = expression.value;
        type.generic_arguments = expression.generic_arguments;
        type.span = expression.span;
        return type;
    }
    if (expression.kind == Expr::Kind::Selector && expression.children.size() == 1
        && expression.children.front()->kind == Expr::Kind::Name) {
        TypeExpr type;
        type.qualifier = expression.children.front()->value;
        type.name = expression.value;
        type.span = expression.span;
        return type;
    }
    if (expression.kind == Expr::Kind::TupleLiteral && expression.children.empty()) {
        TypeExpr unit;
        unit.kind = TypeExpr::Kind::Tuple;
        unit.span = expression.span;
        return unit;
    }
    if (expression.kind == Expr::Kind::TupleLiteral) {
        TypeExpr tuple;
        tuple.kind = TypeExpr::Kind::Tuple;
        tuple.span = expression.span;
        for (const auto &child : expression.children) {
            auto component = type_from_syntax(*child);
            if (!component)
                return std::nullopt;
            GenericArgumentSyntax argument;
            argument.type = std::make_shared<TypeExpr>(std::move(*component));
            argument.span = argument.type->span;
            tuple.generic_arguments.push_back(std::move(argument));
        }
        return tuple;
    }
    if (expression.kind == Expr::Kind::Unary
        && expression.syntax_operator == SyntaxOperator::Dereference
        && expression.children.size() == 1) {
        const auto pointee = type_from_syntax(*expression.children.front());
        if (!pointee.has_value())
            return std::nullopt;
        TypeExpr type;
        type.kind = TypeExpr::Kind::Pointer;
        type.span = expression.span;
        type.element = std::make_shared<TypeExpr>(*pointee);
        return type;
    }
    if (expression.kind == Expr::Kind::Bracket) {
        auto type = type_from_syntax(expression.reference());
        if (!type || type->kind != TypeExpr::Kind::Named || !type->generic_arguments.empty())
            return std::nullopt;
        type->generic_arguments = expression.generic_arguments;
        type->span = expression.span;
        return type;
    }
    return std::nullopt;
}

// Derive access from checked types. Loading a pointer or slice starts a new
// access path; aggregate projections preserve the current path's capability.
template<typename Lookup, typename ReadOnlyRoot>
std::optional<bool> read_only_location(const Expr &expression, const HIRTypeTable &types,
    const Lookup &lookup, const ReadOnlyRoot &read_only_root)
{
    if (read_only_root(expression))
        return true;
    if (expression.kind != Expr::Kind::Selector && expression.kind != Expr::Kind::Bracket
        && !(expression.kind == Expr::Kind::Unary
            && expression.syntax_operator == SyntaxOperator::Dereference))
        return false;
    const auto &base = *expression.children.front();
    const auto id = lookup(base);
    if (!id)
        return std::nullopt;
    auto type = &types.records[types.resolve_alias(*id)];
    if (type->kind == HIRType::Kind::Inference)
        return std::nullopt;
    if (expression.kind == Expr::Kind::Unary || type->kind == HIRType::Kind::Slice)
        return type->read_only;
    if (expression.kind == Expr::Kind::Selector && type->kind == HIRType::Kind::Pointer) {
        bool read_only = false;
        while (type->kind == HIRType::Kind::Pointer) {
            read_only = type->read_only;
            type = &types.records[types.resolve_alias(type->arguments.front().type_id())];
        }
        return read_only;
    }
    return read_only_location(base, types, lookup, read_only_root);
}

[[nodiscard]] ExprPtr generated_boolean(bool value, SourceSpan span)
{
    auto expression = std::make_shared<Expr>();
    expression->kind = Expr::Kind::Boolean;
    expression->value = value ? "true" : "false";
    expression->span = span;
    return expression;
}

[[nodiscard]] ExprPtr generated_call(std::size_t target, SourceSpan span)
{
    auto callee = std::make_shared<Expr>();
    callee->kind = Expr::Kind::Name;
    callee->generated_target = target;
    callee->span = span;
    auto call = std::make_shared<Expr>();
    call->kind = Expr::Kind::Call;
    call->span = span;
    call->children.push_back(std::move(callee));
    return call;
}

// Keep the catch outside the source function so that early returns and
// recursive calls retain their ordinary semantics.
void append_entry(SourceFile &source, std::size_t body, std::optional<TestOrigin> test)
{
    const auto &function = std::get<FuncDecl>(source.declarations[body].value);
    const auto span = function.span;
    TypeExpr boolean;
    boolean.kind = TypeExpr::Kind::TypeOf;
    boolean.queried_expression = generated_boolean(true, span);
    boolean.span = span;

    FuncDecl completion;
    completion.is_private = true;
    completion.role = test ? FunctionRole::TestBody : FunctionRole::EntryBody;
    completion.name = test ? "$test.run" : "$main.run";
    completion.return_type = boolean;
    completion.uses = function.uses;
    completion.span = span;
    auto invoke = std::make_shared<Stmt>();
    invoke->kind = Stmt::Kind::Expression;
    invoke->expression = generated_call(body, span);
    invoke->span = span;
    completion.body.push_back(std::move(invoke));
    auto success = std::make_shared<Stmt>();
    success->kind = Stmt::Kind::Return;
    success->expression = generated_boolean(true, span);
    success->span = span;
    completion.body.push_back(std::move(success));
    const auto target = source.declarations.size();
    source.declarations.push_back(TopDecl { std::move(completion) });

    auto caught = std::make_shared<Expr>();
    caught->kind = Expr::Kind::Catch;
    caught->span = span;
    caught->children.push_back(generated_call(target, span));
    auto failure = std::make_shared<CatchClause>();
    failure->wildcard = true;
    failure->value = generated_boolean(false, span);
    failure->span = span;
    caught->catch_clauses.push_back(std::move(failure));

    FuncDecl entry;
    entry.is_private = true;
    entry.role = test ? FunctionRole::TestEntry : FunctionRole::Entry;
    entry.name = test ? "$test.entry" : "$main.entry";
    entry.return_type = std::move(boolean);
    entry.test_origin = std::move(test);
    entry.span = span;
    auto result = std::make_shared<Stmt>();
    result->kind = Stmt::Kind::Return;
    result->expression = std::move(caught);
    result->span = span;
    entry.body.push_back(std::move(result));
    source.declarations.push_back(TopDecl { std::move(entry) });
}

} // namespace

TypeChecker::TypeChecker(const std::vector<SourceFile> &files, ModuleBindings imports,
    bool test_mode, bool c_long_32, bool c_char_unsigned, ConstantEvaluationLimits constant_limits,
    unsigned pointer_width)
    : constant_limits_(constant_limits)
    , pointer_width_(pointer_width == 0 ? 64 : pointer_width)
    , files_(files)
    , test_mode_(test_mode)
{
    const auto intern_module = [&](const std::string &path) {
        return module_ids_.try_emplace(path, module_ids_.size() + 1).first->second;
    };
    for (const auto &file : files_)
        file_modules_.push_back(intern_module(file.module_path));
    for (std::size_t file_index = 0; file_index < files_.size(); ++file_index)
        for (std::size_t import_index = 0; import_index < files_[file_index].imports.size();
            ++import_index) {
            const auto &import = files_[file_index].imports[import_index];
            const auto found = imports.find(&files[file_index].imports[import_index]);
            import_modules_.emplace(
                &import, intern_module(found == imports.end() ? import.path : found->second));
        }
    const auto &core = core_declarations();
    for (const auto &type : core) {
        symbols_.add(&type);
        symbols_.parameters.emplace(&type, std::vector<SymbolId> { });
        const auto key = module_symbol_key(core_module, type.name);
        const auto entry = types_.emplace(key, TypeRef { &type, 0 }).first;
        type_references_.emplace(symbols_.id(&type), &entry->second);
        const auto *primitive = core_primitive(type);
        if (primitive == nullptr)
            continue;
        auto primitive_type = builtin_type(&type, type.name);
        primitive_type.layout = primitive->layout;
        if (type.name == "__c_long" || type.name == "__c_ulong")
            primitive_type.layout->scalar_bits = c_long_32 ? 32 : 64;
        if (type.name == "__c_char")
            primitive_type.layout->scalar_signed = !c_char_unsigned;
        type_table_.define(std::move(primitive_type));
        if (primitive->layout.scalar_bits.has_value() || primitive->layout.pointer_sized
            || primitive->layout.scalar_boolean)
            scalar_types_.insert(&type);
        if (primitive->default_integer)
            default_integer_type_ = &type;
        if (type.name == "f64")
            default_float_type_ = &type;
        if (primitive->boolean)
            bool_type_ = &type;
    }
    for (const auto &[name, underlying] : std::vector<std::pair<std::string, std::string>> {
             { "__c_char", c_char_unsigned ? "u8" : "i8" },
             { "__c_long", c_long_32 ? "i32" : "i64" },
             { "__c_ulong", c_long_32 ? "u32" : "u64" } }) {
        auto type = type_table_.records[type_table_.intern(
            builtin_type(types_.at(module_symbol_key(core_module, name)).declaration, name))];
        type.declaration_kind = TypeDecl::Kind::Alias;
        type.underlying = type_table_.intern(builtin_type(
            types_.at(module_symbol_key(core_module, underlying)).declaration, underlying));
        type_table_.define(std::move(type));
    }
    byte_slice_type_ = type_table_.slice_type(
        type_table_.intern(
            builtin_type(types_.at(module_symbol_key(core_module, "u8")).declaration, "u8")),
        true);
}

// Publish only checked identities. All facts handed to lowering must use the
// same table, including nested expansions and generic call signatures.
HIRTypeTable TypeChecker::checked_types(SourceBindings &symbols)
{
    HIRTypeTable checked;
    TypeImport import(type_table_, checked);
    TypeAnalysis analysis(type_table_);
    for (const auto &record : type_table_.records)
        if (record.kind != HIRType::Kind::Inference && !analysis.inspect(record.id).inference)
            import.apply(record.id);
    // Type aliases are transparent semantic identities. Resolve them while
    // publishing checked facts so HIR and later phases receive canonical IDs.
    const auto type = [&](TypeId id) { return import.apply(type_table_.resolve_alias(id)); };
    const auto constant = [&](const ConstantExpression &c) { return import.constant(c); };
    const auto constraints = [&](ConstraintSet &set) { set.transform(checked, type, constant); };
    const auto arguments = [&](auto &args) {
        for (auto &arg : args)
            arg = arg.is_type() ? GenericArgument(type(arg.type_id()))
                                : GenericArgument::decode(constant(arg.encode()));
    };
    const auto parameters = [&](auto &&params) {
        for (auto &param : params)
            if (param.constant_type)
                param.constant_type = type(*param.constant_type);
    };
    const auto ids = [&](auto &&values) {
        for (auto &id : values)
            id = type(id);
    };
    using std::views::values;
    parameters(symbols.generic_parameters | values);
    for (auto &set : symbols.bounds | values)
        constraints(set);
    if (auto &eq = symbols.instances.equality_interface; eq)
        eq = type(*eq);
    for (auto &entry : symbols.instances.entries) {
        entry.interface_type = type(entry.interface_type);
        entry.target_type = type(entry.target_type);
        parameters(entry.parameters);
        constraints(entry.constraints);
    }
    for (auto &set : constraints_ | values)
        constraints(set);
    std::unordered_set<CheckedExpressions *> visited;
    std::unordered_set<CheckedHandlerScope *> handlers;
    std::unordered_set<CheckedCatchScope *> catches;
    const auto expressions = [&](CheckedExpressions &facts, const auto &self) -> void {
        if (!visited.insert(&facts).second)
            return;
        ids(facts.global_types | values);
        ids(facts.constant_binding_types | values);
        ids(facts.expression_types | values);
        ids(facts.block_types | values);
        ids(facts.implicit_conversions | values);
        ids(facts.implicit_conversion_sources | values);
        ids(facts.resolved_pattern_payloads | values);
        ids(facts.checked_type_expressions | values);
        ids(facts.parameter_value_types | values);
        for (auto &v : facts.constant_binding_values | values)
            v = constant(v);
        for (auto &v : facts.constant_expressions | values)
            if (v)
                v = constant(*v);
        for (auto &[pattern, payload] : facts.selected_payloads | values)
            payload = constant(payload);
        for (auto &v : facts.switch_case_values | values)
            v = constant(v);
        for (auto &args : facts.expression_generic_arguments | values)
            arguments(args);
        for (auto &closure : facts.closures | values) {
            ids(closure.effects);
            parameters(closure.parameters);
        }
        for (auto &resolved : facts.resolved_expressions | values) {
            if (resolved.constant)
                resolved.constant = constant(*resolved.constant);
            if (auto &call = resolved.interface_call; call) {
                call->map_signature(type);
                constraints(call->constraints);
                arguments(call->generic_arguments);
            }
        }
        for (auto &call : facts.effect_calls | values) {
            call.effect_type = type(call.effect_type);
            arguments(call.arguments);
        }
        for (auto &pack : facts.parameter_packs | values)
            ids(pack);
        for (auto &call : facts.variadic_calls | values)
            ids(call.element_types);
        for (auto &args : facts.call_arguments | values)
            for (auto &arg : args) {
                arg.type = type(arg.type);
                if (arg.conversion)
                    arg.conversion = type(*arg.conversion);
            }
        for (auto &call : facts.function_instances | values)
            arguments(call.arguments);
        for (auto &bounds : facts.inferred_function_effect_bounds | values)
            ids(bounds.uses);
        for (auto &scope : facts.handler_selections | values)
            if (scope && handlers.insert(scope.get()).second)
                for (auto &binding : scope->bindings) {
                    binding.effect = type(binding.effect);
                    for (auto &op : binding.operations)
                        op.receiver_type = type(op.receiver_type);
                }
        for (auto &scope : facts.catch_scopes | values) {
            if (!scope || !catches.insert(scope.get()).second)
                continue;
            for (auto &binding : scope->bindings) {
                binding.effect_type = type(binding.effect_type);
                arguments(binding.operation_arguments);
            }
        }
        for (auto &iterations : facts.compile_time_expansions | values)
            for (auto &iteration : iterations) {
                iteration.item_type = type(iteration.item_type);
                if (iteration.body)
                    self(*iteration.body, self);
            }
    };
    expressions(facts_, expressions);
    for (auto &dispatch : effect_dispatches_) {
        dispatch.result = type(dispatch.result);
        arguments(dispatch.arguments);
        arguments(dispatch.call_arguments);
        arguments(dispatch.operation_arguments);
        parameters(dispatch.generic_parameters);
        constraints(dispatch.constraints);
        expressions(dispatch.body, expressions);
    }
    for (auto &dispatch : catch_dispatches_) {
        ids(dispatch.parameter_types);
    }
    for (auto &instance : function_instances_) {
        arguments(instance.specialization_arguments);
        ids(instance.bindings.types | values);
        for (auto &v : instance.bindings.constants | values)
            v = constant(v);
        for (auto &pack : instance.bindings.packs | values)
            arguments(pack);
        for (auto &effect : instance.operation_uses) {
            effect.effect = type(effect.effect);
            arguments(effect.arguments);
        }
        parameters(instance.parameters);
        constraints(instance.constraints);
        expressions(instance.body, expressions);
    }
    checked.complete_instances();
    if (import.imported_inference())
        report(0, "type cannot be inferred");
    return checked;
}

CompileConditionResult TypeChecker::select_compile_conditions(
    const std::vector<std::pair<std::size_t, const IfDecl *>> &conditions)
{
    type_table_.constant_application
        = [this](HIRTypeTable &, const ConstantExpression &application) {
              return specialize_constant_application(application);
          };
    // Only index names here. An ordinary declaration may depend on an import
    // supplied by the very branch we are about to select.
    condition_bindings_.emplace();
    index_declarations();
    validate_imports();
    index_parameters();
    CompileConditionResult result;
    result.diagnostics = diagnostics_.take();
    // Condition expressions are evaluated against a provisional declaration
    // view. Their diagnostics are speculative until that view has no earlier
    // semantic errors. Keep them separate so a primary error cannot acquire
    // diagnostics from dependent standard-library conditions.
    std::vector<DiagnosticRecord> condition_diagnostics;
    for (const auto &[file, conditional] : conditions) {
        current_file_ = file;
        std::optional<std::size_t> selected = conditional->branches.size();
        for (std::size_t branch = 0; branch < conditional->branches.size(); ++branch) {
            const auto &expression = *conditional->branches[branch].condition;
            const auto checkpoint = diagnostics_.checkpoint();
            auto value = resolve_constant_syntax(expression, file, current_parameters());
            if (value)
                value = TypeSubstitution(type_table_).constant(*value);
            std::optional<bool> condition;
            if (!diagnostics_.changed_since(checkpoint)) {
                if (value && !value->dependent())
                    condition = evaluate_condition(*value, expression.span, "if");
                else
                    report(file, "module-level if condition must be a compile-time bool constant",
                        expression.span);
            }
            if (diagnostics_.changed_since(checkpoint)) {
                auto probe_diagnostics = diagnostics_.take();
                condition_diagnostics.insert(condition_diagnostics.end(),
                    std::make_move_iterator(probe_diagnostics.begin()),
                    std::make_move_iterator(probe_diagnostics.end()));
                condition.reset();
            }
            if (!condition) {
                selected.reset();
                break;
            }
            if (*condition) {
                selected = branch;
                break;
            }
        }
        result.selections.push_back(selected);
    }
    // A primary declaration or binding error explains why condition selection
    // could not proceed. Publish condition diagnostics only when it is the
    // first failing phase.
    if (result.diagnostics.empty())
        result.diagnostics.insert(result.diagnostics.end(),
            std::make_move_iterator(condition_diagnostics.begin()),
            std::make_move_iterator(condition_diagnostics.end()));
    std::vector<DiagnosticRecord> unique;
    unique.reserve(result.diagnostics.size());
    for (auto &diagnostic : result.diagnostics) {
        const auto duplicate = std::ranges::any_of(unique, [&](const auto &existing) {
            return existing.span.file_index == diagnostic.span.file_index
                && existing.span.begin_offset == diagnostic.span.begin_offset
                && existing.span.end_offset == diagnostic.span.end_offset
                && existing.message == diagnostic.message
                && existing.severity == diagnostic.severity;
        });
        if (!duplicate)
            unique.push_back(std::move(diagnostic));
    }
    result.diagnostics = std::move(unique);
    return result;
}

std::optional<bool> TypeChecker::evaluate_condition(
    const ConstantExpression &value, SourceSpan span, std::string_view keyword)
{
    if (constant_primitive(constant_type(value)) != bool_type_) {
        report(current_file_, std::format("{} condition must have type bool", keyword), span);
        return std::nullopt;
    }
    if (const auto scalar = evaluate(value))
        if (const auto *condition = std::get_if<bool>(&*scalar))
            return *condition;
    report(current_file_, "constant expression is invalid", span);
    return std::nullopt;
}

TypeCheckResult TypeChecker::check(bool check_unsafe)
{
    type_table_.constant_application
        = [this](HIRTypeTable &, const ConstantExpression &application) {
              return specialize_constant_application(application);
          };
    collect_declarations();
    validate_imports();
    if (!diagnostics_.empty())
        return TypeCheckResult { diagnostics_.take(), { } };
    bind_type_syntax();
    if (!diagnostics_.empty())
        return TypeCheckResult { diagnostics_.take(), { } };
    for (const auto &file : files_) {
        current_file_ = file.file_index;
        for (const auto &expression : file.compile_errors)
            execute_compile_error(*expression, current_file_, { });
    }
    if (!diagnostics_.empty())
        return TypeCheckResult { diagnostics_.take(), { } };
    // Self bindings are fixed after syntax binding. Index their identities
    // once instead of searching every declaration at each method expression.
    for (const auto &[declaration, scope] : symbols_.scopes)
        if (const auto self = scope.find(self_type_name); self != scope.end())
            self_parameters_.push_back(self->second);
    std::ranges::sort(self_parameters_);
    self_parameters_.erase(
        std::unique(self_parameters_.begin(), self_parameters_.end()), self_parameters_.end());
    // Integer-backed enum constants are needed while checking ordinary const
    // bindings. Validate the declaration again below, but publish the values
    // early so conversions such as `i32(X.A)` can be resolved as constants.
    for (const auto &file : files_) {
        for (const auto &top : file.declarations) {
            const auto *type = std::get_if<TypeDecl>(&top.value);
            if (type == nullptr || type->kind != TypeDecl::Kind::Enum || !type->underlying
                || type->underlying->terms.size() != 1)
                continue;
            const auto found = facts_.checked_type_expressions.find(&*type->underlying);
            if (found == facts_.checked_type_expressions.end())
                continue;
            const auto underlying = type_table_.records[found->second];
            std::optional<BigInt> next_value { BigInt(0) };
            for (const auto &variant : type->variants) {
                auto value = variant.value
                    ? resolve_constant_syntax(*variant.value, file.file_index, { })
                    : std::optional { ConstantExpression::integer_value(*next_value) };
                if (!value || !constant_matches_type(*value, underlying))
                    continue;
                value = convert_constant_value(std::move(*value), underlying,
                    variant.value ? variant.value->span : variant.span);
                if (!value)
                    continue;
                const auto integer = concrete_integer(*value);
                if (!integer)
                    continue;
                facts_.enum_variant_values.insert_or_assign(&variant, std::move(*value));
                next_value = *integer + BigInt(1);
            }
        }
    }
    for (const auto &[name, binding] : constant_bindings_) {
        const auto &declaration = *binding.declaration;
        if (declaration.generic_parameters.empty())
            continue;
        const auto &scope = symbols_.scopes.at(&declaration);
        for (std::size_t index = 0; index < declaration.parameter_constraints.size(); ++index) {
            const auto &syntax = declaration.parameter_constraints[index];
            if (!syntax)
                continue;
            resolve_constraint(*syntax, binding.file_index, scope);
            validate_constraint(*syntax, binding.file_index, declaration.generic_parameters);
            if (declaration.generic_parameter_packs.size() > index
                && declaration.generic_parameter_packs[index]
                && symbols_.generic_parameters.at(symbols_.parameters.at(&declaration)[index]).kind
                    == GenericParameter::Kind::Type)
                report(binding.file_index,
                    "generic constant type parameter packs must be unconstrained", syntax->span);
            validate_interface_constraint(*syntax, binding.file_index);
        }
        if (declaration.declared_type) {
            const auto type
                = resolve_type_syntax(*declaration.declared_type, binding.file_index, scope);
            facts_.checked_type_expressions[&*declaration.declared_type] = type_table_.intern(type);
            validate_type(type, binding.file_index, declaration.generic_parameters);
        }
    }
    if (!diagnostics_.empty())
        return TypeCheckResult { diagnostics_.take(), { } };
    for (std::size_t index = 0; index < constant_queries_.size(); ++index) {
        ConstantExpression query;
        query.kind = ConstantExpression::Kind::Deferred;
        query.parameter = static_cast<std::uint32_t>(index);
        resolve_constant_queries(query);
    }
    if (!diagnostics_.empty())
        return TypeCheckResult { diagnostics_.take(), { } };
    for (const auto &[type, file] : pending_constant_types_)
        check_constant_type(type, file);
    pending_constant_types_.clear();
    for (const auto &[name, binding] : constant_bindings_) {
        if (!binding.declaration->generic_parameters.empty())
            continue;
        if (auto value = resolve_const_binding(binding)) {
            *value = TypeSubstitution(type_table_).constant(*value);
            if (!concrete_constant(*value, type_table_))
                report(binding.file_index, "const initializer has no valid concrete value",
                    binding.declaration->span);
            else {
                constant_values_.insert_or_assign(binding.declaration, std::move(value));
                const auto &checked = *constant_values_.at(binding.declaration);
                if (checked.is_typed() && !files_[binding.file_index].is_virtual) {
                    facts_.constant_binding_types.insert_or_assign(
                        binding.declaration, type_table_.intern(constant_type(checked)));
                    facts_.constant_binding_values.insert_or_assign(binding.declaration, checked);
                }
            }
        }
    }
    const bool has_typed_global_constant
        = std::ranges::any_of(constant_bindings_, [&](const auto &entry) {
              return facts_.constant_binding_types.contains(entry.second.declaration);
          });
    if (has_typed_global_constant && !facts_.global_initializer) {
        global_initializer_.name = "__global_init";
        global_initializer_.uses.emplace();
        const auto id = static_cast<FunctionId>(symbols_.functions.size());
        symbols_.functions.emplace(&global_initializer_, id);
        symbols_.parameters.emplace(&global_initializer_, std::vector<SymbolId> { });
        symbols_.scopes.emplace(
            &global_initializer_, std::unordered_map<std::string, SymbolId> { });
        facts_.global_initializer = id;
    }
    if (!diagnostics_.empty())
        return TypeCheckResult { diagnostics_.take(), { } };
    validate_type_cycles();
    if (!diagnostics_.empty())
        return TypeCheckResult { diagnostics_.take(), { } };
    collect_methods();
    validate_declarations();
    if (!diagnostics_.empty())
        return TypeCheckResult { diagnostics_.take(), { } };
    validate_instance_headers();
    if (!diagnostics_.empty())
        return TypeCheckResult { diagnostics_.take(), { } };
    validate_instance_coherence();
    if (!diagnostics_.empty())
        return TypeCheckResult { diagnostics_.take(), { } };
    validate_instances();
    validate_effect_implementations();
    if (!diagnostics_.empty())
        return TypeCheckResult { diagnostics_.take(), { } };
    method_candidate_cache_.clear();
    validate_function_bodies();
    validate_effect_contracts();
    if (facts_.global_initializer)
        checked_effect_bound(global_initializer_, direct_effects_[&global_initializer_], true);
    for (const auto &[id, reference] : function_sources_) {
        static_cast<void>(id);
        if (!reference.declaration->export_symbol)
            continue;
        const auto bound = facts_.inferred_function_effect_bounds.find(reference.declaration);
        if (bound != facts_.inferred_function_effect_bounds.end() && !bound->second.empty())
            report(reference.file_index, "C exports must handle all effects within the callback",
                reference.declaration->span);
    }
    if (!test_mode_ && !main_function_)
        report(0, "compilation unit must define exactly one `main` function");
    if (!diagnostics_.empty())
        return TypeCheckResult { diagnostics_.take(), { } };
    const auto categorize = [&](CheckedExpressions &facts, const auto &self) -> void {
        for (const auto &[expression, type] : facts.expression_types)
            facts.expression_categories.emplace(expression,
                classify_expression_category(*expression, type_table_.records[type], facts));
        for (auto &[statement, iterations] : facts.compile_time_expansions) {
            static_cast<void>(statement);
            for (auto &iteration : iterations)
                if (iteration.body)
                    self(*iteration.body, self);
        }
    };
    categorize(facts_, categorize);
    for (auto &dispatch : effect_dispatches_)
        categorize(dispatch.body, categorize);
    for (auto &instance : function_instances_)
        categorize(instance.body, categorize);
    // The constant specialization service retains its original symbol and type IDs.
    const bool keep_service = !generic_constant_declarations_.empty();
    auto symbols = keep_service ? symbols_ : std::move(symbols_);
    decltype(facts_.checked_type_expressions) syntax_types;
    if (keep_service)
        syntax_types = facts_.checked_type_expressions;
    auto checked = checked_types(symbols);
    if (!diagnostics_.empty())
        return TypeCheckResult { diagnostics_.take(), { } };
    auto typed = make_hir_program(std::move(checked), files_, facts_, symbols, effect_dispatches_,
        catch_dispatches_, function_instances_, constraints_, test_mode_);
    if (keep_service)
        facts_.checked_type_expressions = std::move(syntax_types);
    resolve_object_lifetimes(typed);
    diagnostics_ = check_object_lifetimes(typed, !check_unsafe);
    auto diagnostics = diagnostics_.take();
    typed.types.constant_application = { };
    if (!generic_constant_declarations_.empty()) {
        auto service = std::make_shared<TypeChecker>(std::move(*this));
        service->type_table_.constant_application
            = [owner = service.get()](HIRTypeTable &, const ConstantExpression &application) {
                  return owner->specialize_constant_application(application);
              };
        typed.types.constant_application
            = [service](HIRTypeTable &types, const ConstantExpression &application) {
                  auto imported = TypeImport(types, service->type_table_).constant(application);
                  auto result = service->specialize_constant_application(imported);
                  auto errors = service->diagnostics_.take();
                  for (auto &error : errors)
                      types.constant_diagnostics.emplace_back(std::move(error));
                  return TypeImport(service->type_table_, types).constant(std::move(result));
              };
    }
    return TypeCheckResult { std::move(diagnostics), std::move(typed) };
}

HIRType TypeChecker::builtin_type(const TypeDecl *declaration, std::string name) const
{
    auto result = named_type(std::move(name));
    result.symbol = symbols_.id(declaration);
    return result;
}

// A constant can be forced while solving an unrelated enclosing expression.
std::optional<HIRType> TypeChecker::infer_constant_type(
    const Expr &expression, const HIRType *expected)
{
    const auto saved_depth = std::exchange(expression_depth_, 0);
    auto saved_types = std::move(solved_expression_types_);
    auto saved_arguments = std::move(solved_call_arguments_);
    auto saved_method_arguments = std::move(solved_method_arguments_);
    auto saved_method_owner_arguments = std::move(solved_method_owner_arguments_);
    ++constant_context_depth_;
    auto type = infer_expression(expression, expected);
    --constant_context_depth_;
    expression_depth_ = saved_depth;
    solved_expression_types_ = std::move(saved_types);
    solved_call_arguments_ = std::move(saved_arguments);
    solved_method_arguments_ = std::move(saved_method_arguments);
    solved_method_owner_arguments_ = std::move(saved_method_owner_arguments);
    return type;
}

std::optional<ConstantExpression> TypeChecker::resolve_constant_syntax(const Expr &expression,
    std::size_t file, const std::unordered_map<std::string, SymbolId> &parameters,
    ConstantContext context, const HIRType *expected)
{
    if (constant_depth_ && !charge_constant_work(1, expression.span))
        return std::nullopt;
    // Keep recursive calls out of the large value-resolution frame, including
    // in debug builds where disjoint branches still reserve stack storage.
    if (expression.kind == Expr::Kind::Call && !expression.children.empty()) {
        const auto &callee = *expression.children.front();
        if (callee.reference().kind == Expr::Kind::Name
            && callee.reference().value == "compile_error") {
            if (context == ConstantContext::Required)
                execute_compile_error(expression, file, parameters);
            return std::nullopt;
        }
        if (!(callee.kind == Expr::Kind::Name && is_local_name(callee.value)))
            if (const auto *binding = lookup_variable(callee, file);
                binding && !binding->declaration->generic_parameters.empty())
                return apply_generic_constant(*binding, expression, file, parameters);
    }
    if (expression.kind == Expr::Kind::Bracket && !expression.children.empty()) {
        const auto &base = *expression.children.front();
        if (!(base.kind == Expr::Kind::Name
                && (parameters.contains(base.value) || is_local_name(base.value)))) {
            if (const auto *binding = lookup_variable(base, file); binding
                && !binding->declaration->generic_parameters.empty()
                && (!binding->declaration->is_private
                    || module_key(file) == module_key(binding->file_index))) {
                auto span = expression.span;
                span.begin_offset = base.span.end_offset;
                report(file, "generic constant arguments require `(...)` instead of `[...]`", span);
                return std::nullopt;
            }
        }
    }
    if (expression.kind == Expr::Kind::Unary || expression.kind == Expr::Kind::Binary)
        return resolve_constant_operator_syntax(expression, file, parameters, context);
    if (expression.kind == Expr::Kind::Slice)
        return resolve_constant_slice_syntax(expression, file, parameters);
    return resolve_constant_value_syntax(expression, file, parameters, context, expected);
}

static std::shared_ptr<const ConstantExpression> alignment_expression(
    std::optional<ConstantExpression> expression)
{
    return expression ? std::make_shared<const ConstantExpression>(std::move(*expression))
                      : nullptr;
}

std::optional<std::uint64_t> TypeChecker::alignment_value(const ExprPtr &expression,
    std::size_t file, const std::unordered_map<std::string, SymbolId> &parameters, SourceSpan span)
{
    if (!expression)
        return std::nullopt;
    const auto value = resolve_constant_syntax(*expression, file, parameters);
    if (!value) {
        report(file, "alignment must be a compile-time integer constant", span);
        return std::nullopt;
    }
    const auto integer = concrete_integer(*value);
    if (!integer) {
        // A generic integer parameter is validated after substitution. Keep the
        // declaration well-formed here and defer the range and power-of-two
        // checks to the concrete instance.
        if (value->dependent() && value->integer_type.has_value())
            return std::nullopt;
        report(file, "alignment must be an integer constant", span);
        return std::nullopt;
    }
    if (integer->is_negative() || integer->is_zero()) {
        report(file, "alignment must be greater than zero", span);
        return std::nullopt;
    }
    const auto result = integer->to_uint64();
    if (!result || integer->bit_width() > pointer_width_) {
        report(file, "alignment does not fit in usize for the selected target", span);
        return std::nullopt;
    }
    if ((*result & (*result - 1)) != 0) {
        report(file, "alignment must be a power of two", span);
        return std::nullopt;
    }
    return result;
}

std::optional<ConstantExpression> TypeChecker::resolve_constant_value_syntax(const Expr &expression,
    std::size_t file, const std::unordered_map<std::string, SymbolId> &parameters,
    ConstantContext context, const HIRType *expected)
{
    if (executing_constant_ && expression.kind == Expr::Kind::Name) {
        for (std::size_t i = scopes_.size(); i > 0; --i) {
            if (const auto local = scopes_[i - 1].find(expression.value);
                local != scopes_[i - 1].end()) {
                if (local->second.constant)
                    return local->second.constant;
                if (i <= constant_frames_.size()) {
                    if (const auto value = constant_frames_[i - 1].find(expression.value);
                        value != constant_frames_[i - 1].end()) {
                        if (value->second.value) {
                            return value->second.value;
                        } else {
                            report(file, "read of uninitialized compile-time variable",
                                expression.span);
                            return std::nullopt;
                        }
                    }
                }
                return std::nullopt;
            }
        }
    }
    if (expression.kind == Expr::Kind::Name)
        if (const auto capture = pending_type_captures_.find(expression.value);
            capture != pending_type_captures_.end() && !capture->second.is_type())
            return capture->second.constant();
    if (context != ConstantContext::Ordinary && !check_member_reference(expression, file))
        return std::nullopt;
    if (expression.kind == Expr::Kind::Floating && expression.float_value)
        return ConstantExpression::float_value(*expression.float_value);
    if (expression.kind == Expr::Kind::Integer && expression.integer_value)
        return ConstantExpression::integer_value(*expression.integer_value);
    if (expression.kind == Expr::Kind::Boolean)
        return ConstantExpression::boolean_value(expression.value == "true");
    if (expression.kind == Expr::Kind::String && !expression.c_string)
        return ConstantExpression::string_value(expression.value);
    if (context == ConstantContext::Required && expression.kind == Expr::Kind::TupleLiteral) {
        HIRType tuple;
        tuple.kind = HIRType::Kind::Tuple;
        if (const auto found = facts_.expression_types.find(&expression);
            found != facts_.expression_types.end())
            tuple = resolve_alias(type_table_.records[found->second]);
        const auto target = expected ? resolve_alias(*expected) : HIRType { };
        std::vector<ConstantExpression> values;
        for (std::size_t i = 0; i < expression.children.size(); ++i) {
            const auto *component
                = target.kind == HIRType::Kind::Tuple && i < target.arguments.size()
                ? &type_table_.records[target.arguments[i].type_id()]
                : nullptr;
            auto value = resolve_constant_syntax(
                *expression.children[i], file, parameters, context, component);
            if (!value)
                return std::nullopt;
            if (tuple.arguments.size() < expression.children.size())
                tuple.arguments.emplace_back(type_table_.intern(constant_type(*value)));
            values.push_back(std::move(*value));
        }
        return ConstantExpression::aggregate_value(type_table_.intern(tuple), std::move(values));
    }
    if (context == ConstantContext::Required && expression.kind == Expr::Kind::StructLiteral) {
        TypeExpr type_syntax;
        type_syntax.kind = TypeExpr::Kind::Named;
        type_syntax.name = expression.value;
        type_syntax.qualifier = expression.qualifier;
        type_syntax.generic_arguments = expression.generic_arguments;
        type_syntax.span = expression.span;
        type_syntax.span.end_offset = std::min(
            expression.span.end_offset, expression.span.begin_offset + expression.value.size());
        const auto resolved_type = resolve_type_syntax(type_syntax, file, parameters);
        const auto *reference = lookup_type(expression, file);
        if (!reference) {
            check_constant_type(resolved_type, file);
            return std::nullopt;
        }
        const auto &representation = representation_decl(*reference->declaration);
        if (representation.kind != TypeDecl::Kind::Struct) {
            report(file, "structure type not found: `" + expression.value + "`", expression.span);
            return std::nullopt;
        }
        const auto checkpoint = diagnostics_.checkpoint();
        if (condition_bindings_)
            bind_condition_type(representation);
        if (diagnostics_.changed_since(checkpoint))
            return std::nullopt;
        const auto type = resolved_type_id(resolved_type);
        type_table_.complete_instances();
        const auto record = type_table_.records[type];
        if (expression.names.size() != expression.children.size()) {
            report(file, "invalid structure literal", expression.span);
            return std::nullopt;
        }
        std::vector<ConstantExpression> values;
        values.reserve(expression.children.size());
        std::unordered_set<std::string> seen;
        for (std::size_t index = 0; index < expression.children.size(); ++index) {
            const auto &name = expression.names[index];
            if (!seen.insert(name).second) {
                report(file, "duplicate structure field `" + name + "`", expression.span);
                return std::nullopt;
            }
            const auto field = std::find_if(record.fields.begin(), record.fields.end(),
                [&](const auto &candidate) { return candidate.name == name; });
            if (field == record.fields.end()) {
                report(file, "unknown structure field `" + name + "`", expression.span);
                return std::nullopt;
            }
            if (field->is_private
                && module_key(type_decl_file(representation)) != module_key(file)) {
                report(file, "private field cannot be initialized from another module",
                    expression.span);
                return std::nullopt;
            }
            const auto field_type = field->type;
            auto value = resolve_constant_syntax(*expression.children[index], file, parameters,
                context, &type_table_.records[field_type]);
            if (!value)
                return std::nullopt;
            if (!constant_matches_type(*value, type_table_.records[field_type])) {
                report_type_mismatch(file, std::format("structure field `{}`", name),
                    type_table_.records[field_type], constant_type(*value),
                    expression.children[index]->span);
                return std::nullopt;
            }
            if (constant_depth_)
                value = convert_constant_value(std::move(*value), type_table_.records[field_type],
                    expression.children[index]->span);
            else
                *value = contextualize_constant(std::move(*value), type_table_.records[field_type]);
            if (!value)
                return std::nullopt;
            values.push_back(std::move(*value));
        }
        if (seen.size() != record.fields.size()) {
            report(file, "structure literal must initialize every field", expression.span);
            return std::nullopt;
        }
        return ConstantExpression::aggregate_value(type, std::move(values), expression.names);
    }
    if (context == ConstantContext::Required && expression.kind == Expr::Kind::ArrayLiteral
        && expression.type_expression) {
        auto type = resolve_type_syntax(*expression.type_expression, file, parameters);
        if (type.kind == HIRType::Kind::Array && !type.array_length) {
            type.array_length = ConstantExpression::integer_value(
                BigInt(static_cast<std::int64_t>(expression.children.size())));
        }
        const auto type_id = type_table_.intern(type);
        const auto element = type.arguments.empty()
            ? std::optional<HIRType> { }
            : std::optional<HIRType> { type_table_.records[type.arguments.front().type_id()] };
        std::vector<ConstantExpression> values;
        values.reserve(expression.children.size());
        for (const auto &child : expression.children) {
            auto value = resolve_constant_syntax(
                *child, file, parameters, context, element ? &*element : nullptr);
            if (!value)
                return std::nullopt;
            if (element && !constant_matches_type(*value, *element)) {
                report_type_mismatch(
                    file, "array element", *element, constant_type(*value), child->span);
                return std::nullopt;
            } else if (element) {
                if (constant_depth_)
                    value = convert_constant_value(std::move(*value), *element, child->span);
                else
                    *value = contextualize_constant(std::move(*value), *element);
            }
            if (!value)
                return std::nullopt;
            values.push_back(std::move(*value));
        }
        if (type.array_length) {
            const auto count = ConstantExpression::integer_value(
                BigInt(static_cast<std::int64_t>(values.size())));
            require_constant({ BinaryConstantConstraint(BinaryConstantConstraint::Kind::Equal,
                                   *type.array_length, count),
                { expression.span } });
        }
        return ConstantExpression::aggregate_value(type_id, std::move(values));
    }
    const auto enum_variant = [&](const Expr &syntax) -> std::optional<VariantRef> {
        if (syntax.kind == Expr::Kind::Name && file < imported_symbols_.size()
            && !(file == current_file_ && is_local_name(syntax.value))) {
            const auto found = imported_symbols_[file].find(syntax.value);
            if (found != imported_symbols_[file].end())
                if (const auto *imported = std::get_if<ImportedVariant>(&found->second.target))
                    return VariantRef { imported->enum_declaration, imported->variant };
        }
        if (syntax.kind != Expr::Kind::Selector || syntax.children.size() != 1)
            return std::nullopt;
        const auto &resolved = resolve_selector(syntax, file);
        if (!resolved.enum_type)
            return std::nullopt;
        return VariantRef { resolved.enum_type, resolved.variant };
    };
    const auto enum_instance
        = [&](const Expr &syntax, const VariantRef &variant) -> std::optional<TypeId> {
        const auto checkpoint = diagnostics_.checkpoint();
        if (condition_bindings_)
            bind_condition_type(*variant.enum_declaration);
        if (context != ConstantContext::Ordinary && !variant.enum_declaration->parameters.empty()) {
            // An enclosing constructor may already have solved this entire subtree.
            if (const auto found = facts_.expression_types.find(&expression);
                found != facts_.expression_types.end())
                return found->second;
            const auto inferred = infer_constant_type(expression, expected);
            if (!inferred || diagnostics_.changed_since(checkpoint))
                return std::nullopt;
            return type_table_.intern(*inferred);
        }
        auto type = builtin_type(variant.enum_declaration, variant.enum_declaration->name);
        if (syntax.kind == Expr::Kind::Selector && syntax.children.size() == 1) {
            if (const auto self = resolve_selector(syntax, file).self_enum)
                type = type_table_.records[*self];
            else if (const auto owner = type_from_syntax(*syntax.children.front()))
                type = resolve_alias(resolve_type_syntax(*owner, file, parameters));
        }
        check_constant_type(type, file);
        if (diagnostics_.changed_since(checkpoint))
            return std::nullopt;
        return type_table_.intern(type);
    };
    if (expression.kind == Expr::Kind::Name || expression.kind == Expr::Kind::Selector) {
        if (const auto variant = enum_variant(expression); variant && variant->variant
            && !variant->variant->payload
            && (context != ConstantContext::Ordinary
                || variant->enum_declaration->underlying.has_value())) {
            const auto type = enum_instance(expression, *variant);
            if (!type)
                return std::nullopt;
            return ConstantExpression::aggregate_value(*type, { }, { }, variant->variant->name);
        }
    }
    if (context != ConstantContext::Ordinary && expression.kind == Expr::Kind::Call
        && expression.children.size() == 2) {
        const auto &callee = expression.children.front()->reference();
        if (const auto variant = enum_variant(callee);
            variant && variant->variant && variant->variant->payload) {
            // Probe runtime payloads before inference unless the owner supplies their context.
            std::optional<ConstantExpression> payload;
            const auto &owner = callee.kind == Expr::Kind::Selector ? *callee.children.front()
                                                                    : *expression.children.front();
            if (context == ConstantContext::Condition && !expected
                && !variant->enum_declaration->parameters.empty()
                && owner.generic_arguments.empty()) {
                payload
                    = resolve_constant_syntax(*expression.children[1], file, parameters, context);
                if (!payload)
                    return std::nullopt;
            }
            const auto enum_type = enum_instance(callee, *variant);
            if (!enum_type)
                return std::nullopt;
            const auto payload_type = substitute_payload(type_table_.records[*enum_type],
                member_type(*variant->enum_declaration, *variant->variant->payload));
            if (!payload)
                payload = resolve_constant_syntax(
                    *expression.children[1], file, parameters, context, &payload_type);
            if (!payload)
                return std::nullopt;
            if (!constant_matches_type(*payload, payload_type)) {
                report_type_mismatch(file, "variant payload", payload_type, constant_type(*payload),
                    expression.children[1]->span);
                return std::nullopt;
            }
            if (constant_depth_ || (context == ConstantContext::Condition && !payload->dependent()))
                payload = convert_constant_value(
                    std::move(*payload), payload_type, expression.children[1]->span);
            else
                *payload = contextualize_constant(std::move(*payload), payload_type);
            if (!payload)
                return std::nullopt;
            return ConstantExpression::aggregate_value(
                *enum_type, { std::move(*payload) }, { }, variant->variant->name);
        }
    }
    if (expression.kind == Expr::Kind::Name && !binding_syntax_) {
        const auto found = parameters.find(expression.value);
        if (found != parameters.end() && symbols_.generic_parameters.contains(found->second)
            && symbols_.generic_parameters.at(found->second).variadic) {
            report(file, "parameter pack requires expansion", expression.span);
            return std::nullopt;
        }
    }
    if (expression.kind == Expr::Kind::Name && !binding_syntax_ && file == current_file_)
        if (const auto *binding = local_binding(expression.value))
            return binding->constant;
    if (!(expression.kind == Expr::Kind::Name && parameters.contains(expression.value))) {
        if (const auto *binding = lookup_variable(expression, file);
            binding && binding->declaration->kind == VarDecl::Kind::Const) {
            if (binding->declaration->is_private
                && module_key(file) != module_key(binding->file_index)) {
                if (expression.kind == Expr::Kind::Selector)
                    check_module_member(resolve_selector(expression, file).module_member,
                        expression.children.front()->value, expression.value, file,
                        expression.span);
                else
                    report(file, "private const binding cannot be referenced from another module",
                        expression.span);
                return std::nullopt;
            }
            if (!binding->declaration->generic_parameters.empty()) {
                report(file, "generic constant requires a complete argument list", expression.span);
                return std::nullopt;
            }
            return resolve_const_binding(*binding);
        }
    }
    if (expression.kind == Expr::Kind::Selector || expression.kind == Expr::Kind::Bracket) {
        auto value = resolve_constant_projection_syntax(expression, file, parameters);
        if (value || expression.kind == Expr::Kind::Bracket)
            return value;
    }
    if (expression.kind == Expr::Kind::Name) {
        const auto found = parameters.find(expression.value);
        if (found == parameters.end() || !symbols_.generic_parameters.contains(found->second))
            return std::nullopt;
        const auto &parameter = symbols_.generic_parameters.at(found->second);
        if (parameter.kind == GenericParameter::Kind::Type)
            return std::nullopt;
        auto result = ConstantExpression::parameter_value(found->second);
        if (parameter.kind == GenericParameter::Kind::String) {
            result.string_type = true;
            if (parameter.constant_type)
                result.result_type = *parameter.constant_type;
        } else if (parameter.constant_type)
            result.integer_type
                = constant_integer_type(type_table_.records[*parameter.constant_type]);
        return TypeSubstitution(type_table_, effect_arguments_).constant(result);
    }
    if (expression.kind == Expr::Kind::Selector && expression.value == "len"
        && expression.children.size() == 1) {
        // Ordinary array length reads must preserve evaluation of the base.
        // Only a binding or a field path can be queried here without dropping
        // runtime operations such as a function call or a checked index.
        const auto &operand = *expression.children.front();
        if (context == ConstantContext::Ordinary)
            return std::nullopt;
        if (context == ConstantContext::Condition) {
            const auto *root = &operand;
            while (root->kind == Expr::Kind::Selector && root->children.size() == 1)
                root = root->children.front().get();
            if (root->kind != Expr::Kind::Name)
                return std::nullopt;
        }
        if (binding_syntax_) {
            auto value = std::make_shared<ConstantExpression>();
            value->kind = ConstantExpression::Kind::Invalid;
            ConstantExpression query;
            query.kind = ConstantExpression::Kind::Deferred;
            query.parameter = static_cast<std::uint32_t>(constant_queries_.size());
            query.integer_type = ConstantIntegerType { 64, false, true };
            query.left = value;
            constant_queries_.push_back({ &expression, file, parameters, std::move(value) });
            return query;
        }
        auto base = infer_constant_type(operand);
        if (!base)
            return std::nullopt;
        auto type = resolve_alias(*base);
        while (type.kind == HIRType::Kind::Pointer && type.arguments.size() == 1)
            type = resolve_alias(type_table_.records[type.arguments[0].type_id()]);
        if (type.kind == HIRType::Kind::Array && type.array_length) {
            auto length = ConstantExpression::unary(ScalarOperator::None, *type.array_length);
            length.kind = ConstantExpression::Kind::Contextual;
            length.integer_type = ConstantIntegerType { 64, false, true };
            return length;
        }
        return std::nullopt;
    }
    const auto operand_constant = [&](const Expr &operand) {
        auto value = context == ConstantContext::Ordinary
            ? expression_constant(operand)
            : resolve_constant_syntax(operand, file, parameters, context);
        if (value && constant_depth_)
            value = TypeSubstitution(type_table_, effect_arguments_).constant(*value);
        return value;
    };
    if (expression.kind == Expr::Kind::Call && expression.children.size() == 2) {
        const auto &callee_syntax = *expression.children.front();
        const auto &callee = callee_syntax.reference();
        const auto syntax = type_from_syntax(callee_syntax);
        if (!syntax || syntax->kind != TypeExpr::Kind::Named
            || (!binding_syntax_ && file == current_file_
                && ((callee.kind == Expr::Kind::Name && is_local_name(callee.value))
                    || (callee.kind == Expr::Kind::Selector && callee.children.size() == 1
                        && is_local_name(callee.children.front()->value)))))
            return std::nullopt;
        if (callee.kind == Expr::Kind::Name
            && (callee.value == "sizeof" || callee.value == "alignof")) {
            if (!callee_syntax.generic_arguments.empty())
                return std::nullopt;
            const auto syntax = type_from_syntax(*expression.children[1]);
            if (!syntax)
                return std::nullopt;
            ConstantExpression result;
            result.kind = callee.value == "sizeof" ? ConstantExpression::Kind::Size
                                                   : ConstantExpression::Kind::Alignment;
            auto operand = resolve_type_syntax(*syntax, file, parameters);
            if (!binding_syntax_ && current_function_ && current_function_->owner_target())
                operand = bind_self(operand, type_of(*current_function_->owner_target()));
            check_constant_type(operand, file);
            result.type_operand = type_table_.intern(operand);
            if (condition_bindings_)
                bind_condition_layout(*result.type_operand);
            result.integer_type = ConstantIntegerType { 64, false, true };
            return binding_syntax_ ? result : TypeSubstitution(type_table_).constant(result);
        }
        if (!lookup_type(*syntax, file)
            && (syntax->qualifier || !parameters.contains(syntax->name)))
            return std::nullopt;
        const auto type = resolve_type_syntax(*syntax, file, parameters);
        const auto target = constant_integer_type(type);
        const auto float_target = type_table_.float_type(type_table_.intern(type));
        if (!target && !float_target)
            return std::nullopt;
        auto value = operand_constant(*expression.children[1]);
        if (!value)
            return std::nullopt;
        if (value->category() == ConstantExpression::Category::Aggregate && target) {
            const auto source_id = value->aggregate_type < type_table_.records.size()
                ? type_table_.resolve_alias(value->aggregate_type)
                : TypeId { 0 };
            if (source_id < type_table_.records.size()) {
                const auto &source = type_table_.records[source_id];
                if (source.declaration_kind == TypeDecl::Kind::Enum && source.enum_underlying
                    && same_type(type_table_.records[*source.enum_underlying], type)) {
                    if (const auto *declaration = declaration_for(source); declaration != nullptr) {
                        const auto variant = std::ranges::find_if(
                            declaration->variants, [&](const VariantDecl &candidate) {
                                return candidate.name == value->variant_name;
                            });
                        if (variant != declaration->variants.end())
                            if (const auto found = facts_.enum_variant_values.find(&*variant);
                                found != facts_.enum_variant_values.end())
                                value = found->second;
                    }
                }
            }
        }
        if (value->category() != ConstantExpression::Category::Integer
            && value->category() != ConstantExpression::Category::Floating
            && !(target && value->category() == ConstantExpression::Category::Boolean))
            return std::nullopt;
        check_constant_type(type, file);
        auto result = ConstantExpression::unary(ScalarOperator::None, *value);
        result.kind = ConstantExpression::Kind::Convert;
        result.integer_type = target;
        result.float_type = float_target;
        return result;
    }
    if (expression.kind == Expr::Kind::TypePredicate)
        return resolve_type_predicate(expression, file, parameters);
    return std::nullopt;
}

std::optional<ConstantExpression> TypeChecker::resolve_constant_operator_syntax(
    const Expr &expression, std::size_t file,
    const std::unordered_map<std::string, SymbolId> &parameters, ConstantContext context)
{
    const auto operand_constant = [&](const Expr &operand) {
        auto value = context == ConstantContext::Ordinary
            ? expression_constant(operand)
            : resolve_constant_syntax(operand, file, parameters, context);
        if (value && constant_depth_)
            value = TypeSubstitution(type_table_, effect_arguments_).constant(*value);
        return value;
    };
    const bool logical_or = expression.kind == Expr::Kind::Binary
        && expression.syntax_operator == SyntaxOperator::LogicalOr && collect_type_captures_;
    const bool logical_not = expression.kind == Expr::Kind::Unary
        && expression.syntax_operator == SyntaxOperator::LogicalNot && collect_type_captures_;
    auto saved_captures
        = (logical_or || logical_not) ? std::optional { pending_type_captures_ } : std::nullopt;
    auto left = operand_constant(*expression.children[0]);
    if (saved_captures)
        pending_type_captures_ = *saved_captures;
    if (!left)
        return std::nullopt;
    if (expression.kind == Expr::Kind::Unary) {
        auto result
            = ConstantExpression::unary(resolve_scalar_operator(expression.syntax_operator), *left);
        const auto kind = scalar_operator_kind(result.operation);
        if ((kind == ScalarOperatorKind::UnaryLogical
                && left->category() != ConstantExpression::Category::Boolean)
            || (kind == ScalarOperatorKind::UnaryInteger
                && left->category() != ConstantExpression::Category::Integer
                && !(result.operation == ScalarOperator::Negate
                    && left->category() == ConstantExpression::Category::Floating))
            || (kind != ScalarOperatorKind::UnaryLogical
                && kind != ScalarOperatorKind::UnaryInteger))
            return std::nullopt;
        if (result.operation != ScalarOperator::LogicalNot) {
            result.integer_type = left->integer_type;
            result.float_type = left->float_type;
        }
        return result;
    }
    bool short_circuit = false;
    const bool logical_binary = expression.syntax_operator == SyntaxOperator::LogicalAnd
        || expression.syntax_operator == SyntaxOperator::LogicalOr;
    if (logical_binary) {
        const auto value = evaluate(*left);
        if (value && std::holds_alternative<bool>(*value)) {
            const auto boolean = std::get<bool>(*value);
            short_circuit = boolean == (expression.syntax_operator == SyntaxOperator::LogicalOr);
            if (short_circuit && executing_constant_)
                return ConstantExpression::boolean_value(boolean);
        }
    }
    const auto saved_deferral = defer_constant_applications_;
    defer_constant_applications_ |= short_circuit || (logical_binary && left->dependent());
    auto right = operand_constant(*expression.children[1]);
    defer_constant_applications_ = saved_deferral;
    if (saved_captures)
        pending_type_captures_ = std::move(*saved_captures);
    if (!right)
        return std::nullopt;
    auto a = *left;
    auto b = *right;
    const auto operation = resolve_scalar_operator(expression.syntax_operator);
    if (!charge_constant_operation(operation, a, b, expression.span))
        return std::nullopt;
    const auto kind = scalar_operator_kind(operation);
    const bool shift = kind == ScalarOperatorKind::Shift;
    const bool comparison
        = kind == ScalarOperatorKind::Equality || kind == ScalarOperatorKind::Ordering;
    const bool logical = kind == ScalarOperatorKind::Logical;
    const bool equality = kind == ScalarOperatorKind::Equality;
    if (a.category() == ConstantExpression::Category::Floating
        || b.category() == ConstantExpression::Category::Floating) {
        const auto numeric = [](const ConstantExpression &v) {
            return v.category() == ConstantExpression::Category::Floating
                || (v.category() == ConstantExpression::Category::Integer && !v.is_typed());
        };
        if (!numeric(a) || !numeric(b)
            || (!comparison
                && (operation < ScalarOperator::Add || operation > ScalarOperator::Remainder)))
            return std::nullopt;
        const auto bits = std::max(a.float_type.value_or(0), b.float_type.value_or(0));
        if (bits) {
            const auto convert = [bits](ConstantExpression value) {
                auto result = ConstantExpression::unary(ScalarOperator::None, std::move(value));
                result.kind = ConstantExpression::Kind::Contextual;
                result.float_type = bits;
                return result;
            };
            a = convert(std::move(a));
            b = convert(std::move(b));
        }
        auto result = ConstantExpression::binary(operation, std::move(a), std::move(b));
        if (!comparison && bits)
            result.float_type = bits;
        return result;
    }
    // A fixed byte-array value parameter is represented as a typed string after
    // generic substitution. Compare it by its bytes without invoking runtime
    // equality instances. This is limited to [N]u8 constants and untyped strings.
    if (operation == ScalarOperator::Equal || operation == ScalarOperator::NotEqual) {
        const auto bytes = [&](const ConstantExpression &value) -> std::optional<std::string> {
            if (value.kind == ConstantExpression::Kind::String
                && (!value.is_typed()
                    || type_table_.is_byte_array(
                        type_table_.intern(resolve_alias(constant_type(value))))))
                return value.bytes;
            if (value.kind != ConstantExpression::Kind::Aggregate)
                return std::nullopt;
            const auto type = resolve_alias(constant_type(value));
            if (!type_table_.is_byte_array(type_table_.intern(type)))
                return std::nullopt;
            std::string result;
            result.reserve(value.elements.size());
            for (const auto &element : value.elements) {
                if (!element)
                    return std::nullopt;
                const auto byte = concrete_integer(*element);
                const auto integer = byte ? byte->to_unsigned_bounded(255) : std::nullopt;
                if (!integer)
                    return std::nullopt;
                result.push_back(static_cast<char>(*integer));
            }
            return result;
        };
        const auto left_bytes = bytes(a);
        const auto right_bytes = bytes(b);
        if (left_bytes && right_bytes && (a.is_typed() || b.is_typed())) {
            if (a.is_typed() && b.is_typed()) {
                if (a.result_type && b.result_type
                    && !type_table_.equivalent(*a.result_type, *b.result_type))
                    return std::nullopt;
            } else {
                const auto &typed = a.is_typed() ? a : b;
                const auto &untyped = a.is_typed() ? b : a;
                if (typed.result_type && !constant_matches_type(untyped, constant_type(typed)))
                    return std::nullopt;
            }
            return ConstantExpression::boolean_value(operation == ScalarOperator::Equal
                    ? *left_bytes == *right_bytes
                    : *left_bytes != *right_bytes);
        }
    }
    if (a.kind == ConstantExpression::Kind::Aggregate
        || b.kind == ConstantExpression::Kind::Aggregate)
        return std::nullopt;
    if (a.category() != b.category())
        return std::nullopt;
    if (a.category() == ConstantExpression::Category::String) {
        if (operation != ScalarOperator::Add && !equality)
            return std::nullopt;
        if ((a.is_typed() || b.is_typed()) && !equality)
            return std::nullopt;
        return ConstantExpression::binary(operation, std::move(a), std::move(b));
    }
    if ((logical && !a.is_boolean()) || (a.is_boolean() && !logical && !equality))
        return std::nullopt;
    const auto contextualize = [](ConstantExpression value, ConstantIntegerType type) {
        if (value.integer_type == type)
            return value;
        const auto kind = value.integer_type ? ConstantExpression::Kind::Convert
                                             : ConstantExpression::Kind::Contextual;
        auto result = ConstantExpression::unary(ScalarOperator::None, std::move(value));
        result.kind = kind;
        result.integer_type = type;
        return result;
    };
    if (!shift) {
        const auto operand_type = a.integer_type && b.integer_type
            ? ConstantIntegerType::common(*a.integer_type, *b.integer_type)
            : a.integer_type ? a.integer_type
                             : b.integer_type;
        if (a.integer_type && b.integer_type && !operand_type)
            return std::nullopt;
        if (operand_type) {
            a = contextualize(std::move(a), *operand_type);
            b = contextualize(std::move(b), *operand_type);
        }
    }
    auto result = ConstantExpression::binary(operation, std::move(a), std::move(b));
    if (!comparison && operation != ScalarOperator::LogicalAnd
        && operation != ScalarOperator::LogicalOr)
        result.integer_type = result.left->integer_type;
    return result;
}

std::optional<ConstantExpression> TypeChecker::resolve_constant_projection_syntax(
    const Expr &expression, std::size_t file,
    const std::unordered_map<std::string, SymbolId> &parameters)
{
    const auto projection = [&](ConstantExpression base, const HIRType &type,
                                std::optional<ConstantExpression> index = std::nullopt) {
        ConstantExpression result;
        result.kind = ConstantExpression::Kind::Projection;
        result.result_type = type_table_.intern(type);
        result.left = std::make_shared<const ConstantExpression>(std::move(base));
        result.variant_name = expression.value;
        if (index)
            result.right = std::make_shared<const ConstantExpression>(std::move(*index));
        auto contract = ConstantExpression::aggregate_value(*result.result_type, { });
        if (const auto integer = constant_integer_type(type)) {
            contract = ConstantExpression::integer_value(BigInt { });
            result.integer_type = contract.integer_type = integer;
        } else if (constant_primitive(type) == bool_type_)
            contract = ConstantExpression::boolean_value(false);
        else if (const auto bits = type_table_.float_type(*result.result_type)) {
            contract = ConstantExpression::float_value(BigFloat { });
            result.float_type = contract.float_type = bits;
        } else if (type_table_.is_byte_slice(*result.result_type))
            contract = ConstantExpression::string_value({ });
        result.elements.emplace_back(
            std::make_shared<const ConstantExpression>(std::move(contract)));
        result.typed = true;
        return result;
    };
    if (expression.kind == Expr::Kind::Selector && expression.children.size() == 1) {
        auto base = resolve_constant_syntax(*expression.children.front(), file, parameters);
        if (base)
            *base = TypeSubstitution(type_table_, effect_arguments_).constant(*base);
        if (base && expression.value == "len"
            && (base->kind == ConstantExpression::Kind::String
                || base->kind == ConstantExpression::Kind::Slice)) {
            const auto &type = types_.at(SymbolKey { core_module, "usize" });
            return projection(std::move(*base), builtin_type(type.declaration, "usize"));
        }
        if (base && base->result_type && base->dependent()) {
            const auto type = resolve_alias(type_table_.records[*base->result_type]);
            if (type.kind == HIRType::Kind::Array && expression.value == "len" && type.array_length)
                return type.array_length;
            for (const auto &field : type.fields)
                if (field.name == expression.value) {
                    const auto *structure = find_structure(type);
                    if (field.is_private && structure
                        && module_key(type_decl_file(*structure)) != module_key(file)) {
                        report(file, "private field cannot be referenced from another module",
                            expression.span);
                        return std::nullopt;
                    }
                    return projection(std::move(*base), type_table_.records[field.type]);
                }
        }
        if (base && base->kind == ConstantExpression::Kind::Aggregate) {
            const auto type_id = base->aggregate_type;
            if (type_id < type_table_.records.size()) {
                const auto &type = type_table_.records[type_id];
                if (expression.value == "len" && type.kind == HIRType::Kind::Array) {
                    return ConstantExpression::integer_value(
                        BigInt(static_cast<std::int64_t>(base->elements.size())));
                }
                const auto field = std::find_if(type.fields.begin(), type.fields.end(),
                    [&](const auto &candidate) { return candidate.name == expression.value; });
                if (field != type.fields.end()) {
                    const auto *structure = find_structure(type);
                    if (field->is_private && structure
                        && module_key(type_decl_file(*structure)) != module_key(file)) {
                        report(file, "private field cannot be accessed from another module",
                            expression.span);
                        return std::nullopt;
                    }
                    for (std::size_t index = 0; index < base->member_names.size(); ++index)
                        if (base->member_names[index] == expression.value)
                            return *base->elements[index];
                }
            }
        }
    }
    if (expression.kind == Expr::Kind::Bracket && expression.children.size() == 1
        && expression.generic_arguments.size() == 1
        && expression.generic_arguments.front().expression) {
        auto base = resolve_constant_syntax(*expression.children.front(), file, parameters);
        auto index = resolve_constant_syntax(
            *expression.generic_arguments.front().expression, file, parameters);
        if (base)
            *base = TypeSubstitution(type_table_, effect_arguments_).constant(*base);
        if (index)
            *index = TypeSubstitution(type_table_, effect_arguments_).constant(*index);
        if (base && index) {
            if (base->kind == ConstantExpression::Kind::Aggregate) {
                if (const auto integer = concrete_integer(*index)) {
                    if (const auto offset = integer->to_uint64();
                        offset && *offset < base->elements.size()) {
                        const auto &element = *base->elements[static_cast<std::size_t>(*offset)];
                        if (element.kind == ConstantExpression::Kind::Invalid) {
                            if (inferring_assignment_target_)
                                return std::nullopt;
                            report(file, "read of uninitialized compile-time variable",
                                expression.span);
                            return std::nullopt;
                        }
                        return element;
                    }
                }
            }
            const auto type = resolve_alias(constant_type(*base));
            if (type.kind == HIRType::Kind::Tuple) {
                const auto integer = concrete_integer(*index);
                const auto offset = integer ? integer->to_uint64() : std::nullopt;
                if (offset && *offset < type.arguments.size())
                    return projection(std::move(*base),
                        type_table_
                            .records[type.arguments[static_cast<std::size_t>(*offset)].type_id()],
                        std::move(*index));
                return std::nullopt;
            }
            if ((type.kind == HIRType::Kind::Array || type.kind == HIRType::Kind::Slice)
                && type.arguments.size() == 1
                && index->category() == ConstantExpression::Category::Integer) {
                auto result = projection(std::move(*base),
                    type_table_.records[type.arguments.front().type_id()], std::move(*index));
                require_constant(
                    { UnaryConstantConstraint(UnaryConstantConstraint::Kind::Defined, result),
                        { expression.span } });
                return result;
            }
        }
    }
    return std::nullopt;
}

std::optional<ConstantExpression> TypeChecker::resolve_constant_slice_syntax(const Expr &expression,
    std::size_t file, const std::unordered_map<std::string, SymbolId> &parameters)
{
    if (expression.children.size() < 2)
        return std::nullopt;
    auto base = resolve_constant_syntax(*expression.children.front(), file, parameters);
    auto start = resolve_constant_syntax(*expression.children[1], file, parameters);
    if (!base || !start || start->category() != ConstantExpression::Category::Integer)
        return std::nullopt;
    *base = TypeSubstitution(type_table_, effect_arguments_).constant(*base);
    *start = TypeSubstitution(type_table_, effect_arguments_).constant(*start);
    const auto source_type = resolve_alias(constant_type(*base));
    const auto source_id = type_table_.intern(source_type);
    if (!type_table_.is_byte_array(source_id) && !type_table_.is_byte_slice(source_id))
        return std::nullopt;
    ConstantExpression result;
    result.kind = ConstantExpression::Kind::Slice;
    result.left = std::make_shared<const ConstantExpression>(std::move(*base));
    result.right = std::make_shared<const ConstantExpression>(std::move(*start));
    if (expression.children.size() > 2) {
        auto end = resolve_constant_syntax(*expression.children[2], file, parameters);
        if (!end || end->category() != ConstantExpression::Category::Integer)
            return std::nullopt;
        *end = TypeSubstitution(type_table_, effect_arguments_).constant(*end);
        result.elements.emplace_back(std::make_shared<const ConstantExpression>(std::move(*end)));
    }
    result.result_type = byte_slice_type_;
    result.typed = true;
    return result;
}

std::optional<ConstantExpression> TypeChecker::resolve_type_predicate(const Expr &expression,
    std::size_t file, const std::unordered_map<std::string, SymbolId> &parameters)
{
    if (expression.children.size() != 1 || !expression.type_pattern)
        return std::nullopt;
    const auto subject_syntax = type_from_syntax(*expression.children.front());
    if (!subject_syntax) {
        report(file, "left operand of `is` must denote a type", expression.children.front()->span);
        return std::nullopt;
    }
    const auto checkpoint = diagnostics_.size();
    const auto subject = TypeSubstitution(type_table_, effect_arguments_)
                             .apply(resolve_type_syntax(*subject_syntax, file, parameters));
    const auto *subject_declaration = declaration_for(resolve_alias(subject));
    if (subject.effect_declaration != 0
        || (subject_declaration && subject_declaration->kind == TypeDecl::Kind::Interface)) {
        report(file, "`is` requires a concrete type operand", expression.children.front()->span);
        return std::nullopt;
    }
    check_constant_type(subject, file);
    if (diagnostics_.size() != checkpoint)
        return std::nullopt;
    const auto is_dependent
        = [&](const HIRType &root, const auto &self, std::unordered_set<TypeId> &visited) -> bool {
        if (root.parameter != 0 || (root.array_length && root.array_length->dependent()))
            return true;
        return std::ranges::any_of(root.arguments, [&](const GenericArgument &argument) {
            if (!argument.is_type())
                return argument.constant().dependent();
            if (!visited.insert(argument.type_id()).second)
                return false;
            return self(type_table_.records[argument.type_id()], self, visited);
        });
    };
    std::unordered_set<TypeId> visited;
    const bool dependent_subject = is_dependent(subject, is_dependent, visited);
    const auto &pattern = *expression.type_pattern;
    const auto contains_tuple_rest = [&](const auto &self, const TypeExpr &syntax) -> bool {
        if (syntax.tuple_rest)
            return true;
        if (syntax.element && self(self, *syntax.element))
            return true;
        return std::ranges::any_of(syntax.generic_arguments,
            [&](const auto &argument) { return argument.type && self(self, *argument.type); });
    };
    const bool structural_tuple_pattern = contains_tuple_rest(contains_tuple_rest, pattern);
    const bool queried_pattern = pattern.kind == TypeExpr::Kind::TypeOf;
    const bool parameter_pattern = pattern.kind == TypeExpr::Kind::Named && !pattern.qualifier
        && pattern.generic_arguments.empty() && parameters.contains(pattern.name);
    std::optional<HIRType> expected;
    if (!executing_constant_ && !structural_tuple_pattern
        && (dependent_subject || queried_pattern || parameter_pattern)) {
        expected = resolve_type_syntax(*expression.type_pattern, file, parameters);
        check_constant_type(*expected, file);
        if (diagnostics_.size() != checkpoint)
            return std::nullopt;
    }
    visited.clear();
    if (expected && (dependent_subject || is_dependent(*expected, is_dependent, visited))) {
        ConstantExpression result;
        result.kind = ConstantExpression::Kind::TypeIdentity;
        result.typed = true;
        result.argument_types = { type_table_.intern(subject), type_table_.intern(*expected) };
        return TypeSubstitution(type_table_, effect_arguments_).constant(result);
    }

    auto captures = collect_type_captures_ ? pending_type_captures_
                                           : std::unordered_map<std::string, GenericArgument> { };
    const auto matched = match_type_pattern(
        *expression.type_pattern, subject, file, parameters, captures, true, true);
    if (diagnostics_.size() != checkpoint)
        return std::nullopt;
    if (collect_type_captures_ && matched)
        pending_type_captures_ = std::move(captures);
    return ConstantExpression::boolean_value(matched);
}

HIRType TypeChecker::resolve_type_syntax(const ConstraintExpr &syntax, std::size_t file,
    const std::unordered_map<std::string, SymbolId> &parameters)
{
    if (syntax.terms.size() != 1)
        report(file, "interface composition requires a constraint position", syntax.span);
    return resolve_type_syntax(syntax.terms.front(), file, parameters);
}

std::vector<TypeId> TypeChecker::resolve_constraint(const ConstraintExpr &syntax, std::size_t file,
    const std::unordered_map<std::string, SymbolId> &parameters)
{
    std::vector<TypeId> result;
    result.reserve(syntax.terms.size());
    for (const auto &term : syntax.terms) {
        auto id = type_table_.intern(resolve_type_syntax(term, file, parameters));
        facts_.checked_type_expressions.insert_or_assign(&term, id);
        result.push_back(id);
    }
    return result;
}

HIRType TypeChecker::resolve_type_syntax(const TypeExpr &syntax, std::size_t file,
    const std::unordered_map<std::string, SymbolId> &parameters)
{
    const auto saved_execution = std::exchange(executing_constant_, false);
    struct RestoreExecution {
        bool &flag;
        bool saved;
        ~RestoreExecution() { flag = saved; }
    } restore_execution { executing_constant_, saved_execution };
    HIRType type;
    type.read_only = syntax.read_only;
    type.span = syntax.span;
    type.span.file_index = file;
    switch (syntax.kind) {
    case TypeExpr::Kind::Function:
    case TypeExpr::Kind::CFunction:
        type.kind = syntax.kind == TypeExpr::Kind::Function ? HIRType::Kind::Function
                                                            : HIRType::Kind::CFunction;
        type.c_variadic = syntax.c_variadic;
        break;
    case TypeExpr::Kind::Named:
        type.kind = HIRType::Kind::Named;
        break;
    case TypeExpr::Kind::Pointer:
        type.kind = HIRType::Kind::Pointer;
        break;
    case TypeExpr::Kind::Slice:
        type.kind = HIRType::Kind::Slice;
        break;
    case TypeExpr::Kind::Tuple:
        type.kind = HIRType::Kind::Tuple;
        break;
    case TypeExpr::Kind::TypeOf:
        if (!syntax.queried_expression && !syntax.queried_type) {
            report(file, "`typeof` requires an expression or type", syntax.span);
            return unit_type();
        }
        if (!active_type_queries_.insert(&syntax).second) {
            report(file, "cyclic `typeof` type query", syntax.span);
            return unit_type();
        }
        if (syntax.queried_type && is_typeof_type_operand(*syntax.queried_type, file, parameters))
            type = resolve_type_syntax(*syntax.queried_type, file, parameters);
        else if (syntax.queried_expression)
            type = resolve_typeof_expression(*syntax.queried_expression, file, parameters);
        else {
            report(file, "`typeof` operand is neither a type nor an expression", syntax.span);
            type = unit_type();
        }
        active_type_queries_.erase(&syntax);
        if (constant_depth_ && !binding_syntax_)
            type = TypeSubstitution(type_table_, effect_arguments_).apply(type);
        type.span = syntax.span;
        return type;
    case TypeExpr::Kind::Array:
        type.kind = HIRType::Kind::Array;
        if (syntax.array_length != nullptr) {
            type.array_length = resolve_constant_syntax(*syntax.array_length, file, parameters);
            if (type.array_length && !binding_syntax_)
                type.array_length
                    = TypeSubstitution(type_table_, effect_arguments_).constant(*type.array_length);
        }
        break;
    case TypeExpr::Kind::Never:
        type.kind = HIRType::Kind::Never;
        return type;
    }
    type.name = syntax.qualifier ? *syntax.qualifier + "." + syntax.name : syntax.name;
    if (syntax.kind == TypeExpr::Kind::Named && !syntax.qualifier) {
        if (const auto *captured = type_capture(syntax.name)) {
            if (!syntax.generic_arguments.empty())
                report(file, "a captured type cannot take generic arguments", syntax.span);
            return *captured;
        }
    }
    if (!syntax.qualifier && syntax.name == "void") {
        type.kind = HIRType::Kind::Void;
        if (!syntax.generic_arguments.empty())
            report(file, "void cannot take type arguments", syntax.span);
        return type;
    }
    if (!syntax.name.empty()) {
        if (const auto parameter = parameters.find(syntax.name);
            !syntax.qualifier && parameter != parameters.end()) {
            if (symbols_.generic_parameters.contains(parameter->second)
                && symbols_.generic_parameters.at(parameter->second).kind
                    != GenericParameter::Kind::Type) {
                report(file, "constant argument cannot be used as a type", syntax.span);
                return unit_type();
            }
            if (!binding_syntax_ && symbols_.generic_parameters.contains(parameter->second)
                && symbols_.generic_parameters.at(parameter->second).variadic) {
                report(file, "parameter pack requires expansion", syntax.span);
                return unit_type();
            }
            type.parameter = parameter->second;
        } else {
            const auto key = syntax_symbol(syntax, file);
            if (syntax.qualifier) {
                const auto member = resolve_module_member(key, file);
                if (member.state == ModuleMemberResolution::State::NotModule) {
                    report(file, "unresolved module `" + *syntax.qualifier + "`", syntax.span);
                    return unit_type();
                }
                if (!check_module_member(member, *syntax.qualifier, syntax.name, file, syntax.span))
                    return unit_type();
                if (const auto *found = member.get<TypeRef>()) {
                    type.symbol = symbols_.id(found->declaration);
                    type.name = found->declaration->name;
                } else if (const auto *effect = member.get<EffectRef>()) {
                    type.effect_declaration = symbols_.id(effect->declaration);
                    type.effect_kind = effect->declaration->is_error
                        ? HIRType::EffectKind::Error
                        : HIRType::EffectKind::Ordinary;
                    type.name = effect->declaration->name;
                } else if (member.state == ModuleMemberResolution::State::Found) {
                    report(file,
                        "member `" + *syntax.qualifier + "." + syntax.name
                            + "` cannot be used as a type",
                        syntax.span);
                    return unit_type();
                }
            } else if (const auto *found = lookup_type(syntax, file)) {
                type.symbol = symbols_.id(found->declaration);
                type.name = found->declaration->name;
            } else if (const auto effect = effects_.find(key); effect != effects_.end()) {
                type.effect_declaration = symbols_.id(effect->second.declaration);
                type.effect_kind = effect->second.declaration->is_error
                    ? HIRType::EffectKind::Error
                    : HIRType::EffectKind::Ordinary;
                type.name = effect->second.declaration->name;
            }
        }
    }
    if (condition_bindings_ && type.kind == HIRType::Kind::Named) {
        if (const auto *source = declaration_for(type)) {
            if (source->kind == TypeDecl::Kind::Alias)
                bind_condition_type(*source);
            else if (!source->parameter_constraints.empty())
                bind_condition_parameters(
                    source, type_decl_file(*source), source->parameter_constraints);
        } else if (!type.parameter && !type.effect_declaration) {
            report(file, "unresolved type `" + type.name + "`", syntax.span);
        }
    }
    for (const auto &effect : syntax.function_effects) {
        const auto requirement = resolve_type_syntax(effect, file, parameters);
        if (!requirement.effect_declaration)
            report(file, "expected named effect", effect.span);
        type.function_effects.push_back(type_table_.intern(requirement));
    }
    std::ranges::sort(type.function_effects);
    auto [first_effect, last_effect] = std::ranges::unique(type.function_effects);
    type.function_effects.erase(first_effect, last_effect);
    if (syntax.element)
        type.arguments.emplace_back(
            type_table_.intern(resolve_type_syntax(*syntax.element, file, parameters)));
    for (const auto &argument : syntax.generic_arguments) {
        if (syntax.kind == TypeExpr::Kind::Tuple && argument.expansion) {
            const auto &element = *argument.type;
            const auto found = parameters.find(element.name);
            if (element.qualifier || !element.generic_arguments.empty() || found == parameters.end()
                || !symbols_.generic_parameters.contains(found->second)
                || !symbols_.generic_parameters.at(found->second).variadic
                || symbols_.generic_parameters.at(found->second).kind
                    != GenericParameter::Kind::Type) {
                report(file, "tuple type expansion requires a type parameter pack", argument.span);
                continue;
            }
            type.tuple_pack = true;
            type.arguments.emplace_back(type_table_.intern(HIRType {
                .name = element.name, .span = element.span, .parameter = found->second }));
        } else {
            type.arguments.push_back(resolve_generic_syntax(argument, file, parameters));
        }
    }
    if (constant_depth_ && !binding_syntax_)
        type = TypeSubstitution(type_table_, effect_arguments_).apply(type);
    return type;
}

void TypeChecker::prepare_query_signatures(const Expr &node, std::size_t file)
{
    for (const auto &child : node.children)
        prepare_query_signatures(*child, file);
    if (node.kind != Expr::Kind::Call)
        for (const auto &argument : node.generic_arguments)
            if (argument.expression)
                prepare_query_signatures(*argument.expression, file);

    const auto prepare_signature
        = [&](const auto &signature, std::size_t file, const FuncDecl *function) {
              const auto saved_file = std::exchange(current_file_, file);
              const auto *saved_function = std::exchange(current_function_, function);
              if (condition_bindings_)
                  bind_condition_parameters(&signature, file, signature.parameter_constraints);
              const auto &scope = symbols_.scopes.at(&signature);
              const auto prepare = [&](const auto &syntax) {
                  if (facts_.checked_type_expressions.contains(&syntax))
                      return;
                  const auto checkpoint = diagnostics_.checkpoint();
                  const auto type = resolve_type_syntax(syntax, file, scope);
                  if (!diagnostics_.changed_since(checkpoint))
                      facts_.checked_type_expressions.emplace(&syntax, type_table_.intern(type));
              };
              for (const auto &parameter : signature.parameters)
                  prepare(parameter.type);
              if (signature.return_type)
                  prepare(*signature.return_type);
              if (signature.uses)
                  for (const auto &effect : *signature.uses)
                      prepare(effect);
              current_file_ = saved_file;
              current_function_ = saved_function;
          };
    const auto prepare_operation = [&](const EffectRef &owner, const InterfaceMethod &operation) {
        if (!condition_bindings_)
            return;
        if (!symbols_.scopes.contains(&operation))
            index_method_parameters(operation, owner.declaration, owner.file_index);
        bind_condition_parameters(
            owner.declaration, owner.file_index, owner.declaration->parameter_constraints);
        prepare_signature(operation, owner.file_index, nullptr);
    };
    // A function value needs its signature even when it is never called.
    const FunctionRef *function = nullptr;
    if (node.kind == Expr::Kind::Name && !is_local_name(node.value)) {
        function = lookup_callee(node, file);
        if (const auto found = imported_symbols_[file].find(node.value);
            found != imported_symbols_[file].end())
            if (const auto *operation = std::get_if<ImportedEffectOperation>(&found->second.target))
                prepare_operation(operation->effect, *operation->operation);
    } else if (node.kind == Expr::Kind::Selector) {
        const auto &resolved = resolve_selector(node, file);
        function = resolved.module_member.get<FunctionRef>();
        if (resolved.operation)
            prepare_operation(*resolved.owner_effect, *resolved.operation);
    }
    if (function)
        prepare_signature(*function->declaration, function->file_index, function->declaration);
}

HIRType TypeChecker::resolve_typeof_expression(const Expr &expression, std::size_t file,
    const std::unordered_map<std::string, SymbolId> &parameters)
{
    const auto saved_file = std::exchange(current_file_, file);
    ++unevaluated_type_query_depth_;
    struct RestoreQuery {
        TypeChecker &checker;
        std::size_t file;
        const std::unordered_map<std::string, SymbolId> *parameters;
        ~RestoreQuery()
        {
            --checker.unevaluated_type_query_depth_;
            checker.current_file_ = file;
            checker.constant_parameters_ = parameters;
        }
    } restore { *this, saved_file, std::exchange(constant_parameters_, &parameters) };
    if (const auto *local
        = expression.kind == Expr::Kind::Name ? local_binding(expression.value) : nullptr;
        local && local->type) {
        if (local->pack)
            report(file, "parameter pack requires expansion", expression.span);
        return type_table_.records[*local->type];
    }
    if (expression.kind == Expr::Kind::Name) {
        if (const auto found = parameters.find(expression.value); found != parameters.end()) {
            if (const auto generic = symbols_.generic_parameters.find(found->second);
                generic != symbols_.generic_parameters.end()
                && generic->second.kind != GenericParameter::Kind::Type
                && generic->second.constant_type)
                return type_table_.records[*generic->second.constant_type];
        }
    }
    if (const auto *global = lookup_global(expression)) {
        if (auto type = check_global(*global))
            return *type;
    } else if (const auto *constant = lookup_constant_binding(expression)) {
        const auto source = std::ranges::find_if(constant_bindings_,
            [&](const auto &entry) { return entry.second.declaration == constant; });
        if (source != constant_bindings_.end()) {
            if (auto value = resolve_const_binding(source->second))
                return constant_type(*value);
        }
    }
    const auto checkpoint = diagnostics_.checkpoint();
    prepare_query_signatures(expression, file);
    if (diagnostics_.changed_since(checkpoint))
        return unit_type();
    if (auto type = infer_expression(expression))
        return *type;
    return unit_type();
}

bool TypeChecker::is_typeof_type_operand(const TypeExpr &syntax, std::size_t file,
    const std::unordered_map<std::string, SymbolId> &parameters) const
{
    if (syntax.kind == TypeExpr::Kind::Pointer || syntax.kind == TypeExpr::Kind::Slice
        || syntax.kind == TypeExpr::Kind::Array)
        return syntax.element && is_typeof_type_operand(*syntax.element, file, parameters);
    switch (syntax.kind) {
    case TypeExpr::Kind::Named:
        if (syntax.name == "void")
            return true;
        if (syntax.qualifier)
            return lookup_type(syntax, file) != nullptr;
        if (const auto found = parameters.find(syntax.name); found != parameters.end())
            if (const auto generic = symbols_.generic_parameters.find(found->second);
                generic != symbols_.generic_parameters.end()
                && generic->second.kind == GenericParameter::Kind::Type)
                return true;
        return lookup_type(syntax, file) != nullptr || type_capture(syntax.name) != nullptr;
    case TypeExpr::Kind::Tuple:
    case TypeExpr::Kind::Function:
    case TypeExpr::Kind::CFunction:
        return std::ranges::all_of(syntax.generic_arguments, [&](const auto &argument) {
            return argument.type && is_typeof_type_operand(*argument.type, file, parameters);
        });
    case TypeExpr::Kind::TypeOf:
        return (syntax.queried_type
                   && is_typeof_type_operand(*syntax.queried_type, file, parameters))
            || (syntax.queried_expression != nullptr);
    case TypeExpr::Kind::Pointer:
    case TypeExpr::Kind::Slice:
    case TypeExpr::Kind::Array:
        return false;
    case TypeExpr::Kind::Never:
        return true;
    }
    return false;
}

const HIRType *TypeChecker::type_capture(std::string_view name) const
{
    if (const auto found = pending_type_captures_.find(std::string(name));
        found != pending_type_captures_.end() && found->second.is_type())
        return &type_table_.records[found->second.type_id()];
    for (const auto &type_capture_scope : std::views::reverse(type_capture_scopes_))
        if (const auto found = type_capture_scope.find(std::string(name));
            found != type_capture_scope.end())
            return &found->second;
    return nullptr;
}

bool TypeChecker::match_type_pattern(const TypeExpr &pattern, const HIRType &candidate,
    std::size_t file, const std::unordered_map<std::string, SymbolId> &parameters,
    std::unordered_map<std::string, GenericArgument> &captures, bool capture_position,
    bool outermost)
{
    const auto actual_id = resolved_type_id(candidate);
    const auto &actual = type_table_.records[actual_id];
    const auto match_capture = [&](std::string_view name, GenericArgument value) {
        if (const auto found = captures.find(std::string(name)); found != captures.end())
            return found->second == value;
        captures.emplace(std::string(name), std::move(value));
        return true;
    };
    const auto known_type_name = [&](const TypeExpr &syntax) {
        return syntax.qualifier || parameters.contains(syntax.name)
            || lookup_type(syntax, file) != nullptr
            || effects_.contains(syntax_symbol(syntax, file));
    };
    if (pattern.kind == TypeExpr::Kind::Named && known_type_name(pattern)) {
        auto base_syntax = pattern;
        base_syntax.generic_arguments.clear();
        const auto referenced = resolve_type_syntax(base_syntax, file, parameters);
        const auto *declaration = declaration_for(resolve_alias(referenced));
        if (referenced.effect_declaration != 0
            || (declaration && declaration->kind == TypeDecl::Kind::Interface)) {
            report(file, "`is` pattern must denote a concrete type", pattern.span);
            return false;
        }
    }
    if (pattern.kind == TypeExpr::Kind::Named && !pattern.qualifier
        && pattern.generic_arguments.empty()) {
        if (const auto found = captures.find(pattern.name); found != captures.end())
            return found->second.is_type()
                && type_table_.equivalent(found->second.type_id(), actual_id);
        if (const auto *existing = type_capture(pattern.name))
            return type_table_.equivalent(type_table_.intern(*existing), actual_id);
        if (!known_type_name(pattern) && capture_position && !outermost) {
            if (local_binding(pattern.name)) {
                report(file, "a value binding cannot be captured as a type", pattern.span);
                return false;
            }
            return match_capture(pattern.name, GenericArgument { actual_id });
        }
    }

    if (pattern.kind == TypeExpr::Kind::Named && !pattern.generic_arguments.empty()) {
        auto base_syntax = pattern;
        base_syntax.generic_arguments.clear();
        const auto base = resolve_type_syntax(base_syntax, file, parameters);
        const auto base_id = resolved_type_id(base);
        const auto &canonical_base = type_table_.records[base_id];
        if (actual.kind != canonical_base.kind || actual.symbol != canonical_base.symbol
            || actual.effect_declaration != canonical_base.effect_declaration
            || actual.arguments.size() != pattern.generic_arguments.size())
            return false;
        for (std::size_t index = 0; index < pattern.generic_arguments.size(); ++index) {
            const auto &written = pattern.generic_arguments[index];
            const auto &given = actual.arguments[index];
            if (given.is_type()) {
                if (!written.type
                    || !match_type_pattern(*written.type, type_table_.records[given.type_id()],
                        file, parameters, captures, true))
                    return false;
            } else if (written.expression) {
                const auto &expression = *written.expression;
                if (expression.kind == Expr::Kind::Name && !parameters.contains(expression.value)
                    && !local_binding(expression.value) && !lookup_constant_binding(expression)) {
                    if (!match_capture(expression.value, GenericArgument { given.constant() }))
                        return false;
                } else {
                    if (expression.kind == Expr::Kind::Name)
                        if (const auto *local = local_binding(expression.value);
                            local && !local->constant) {
                            report(file, "a runtime local cannot determine a type pattern",
                                expression.span);
                            return false;
                        }
                    const auto saved_execution = std::exchange(executing_constant_, false);
                    const auto checkpoint = diagnostics_.size();
                    const auto expected = resolve_constant_syntax(expression, file, parameters);
                    executing_constant_ = saved_execution;
                    if (!expected && diagnostics_.size() == checkpoint)
                        report(file, "generic constant pattern requires a constant expression",
                            expression.span);
                    if (!expected || *expected != given.constant())
                        return false;
                }
            } else
                return false;
        }
        return true;
    }

    if (pattern.kind == TypeExpr::Kind::Array) {
        if (actual.kind != HIRType::Kind::Array || !actual.array_length
            || actual.arguments.size() != 1 || !pattern.element)
            return false;
        bool length_matches = pattern.omitted_array_length;
        if (!pattern.omitted_array_length) {
            if (!pattern.array_length)
                return false;
            const auto &length = *pattern.array_length;
            if (length.kind == Expr::Kind::Name && !parameters.contains(length.value)
                && !local_binding(length.value) && !lookup_constant_binding(length)) {
                auto value = *actual.array_length;
                if (auto converted = convert_constant_value(std::move(value),
                        builtin_type(
                            types_.at(SymbolKey { core_module, "usize" }).declaration, "usize"),
                        length.span))
                    length_matches = match_capture(length.value, GenericArgument { *converted });
            } else {
                if (length.kind == Expr::Kind::Name)
                    if (const auto *local = local_binding(length.value);
                        local && !local->constant) {
                        report(
                            file, "a runtime local cannot determine a type pattern", length.span);
                        return false;
                    }
                const auto saved_execution = std::exchange(executing_constant_, false);
                const auto checkpoint = diagnostics_.size();
                const auto expected = resolve_constant_syntax(length, file, parameters);
                executing_constant_ = saved_execution;
                if (!expected && diagnostics_.size() == checkpoint)
                    report(
                        file, "array length pattern requires a constant expression", length.span);
                const auto a = expected ? evaluate(*expected) : std::nullopt;
                const auto b = evaluate(*actual.array_length);
                length_matches = a && b && *a == *b;
            }
        }
        return length_matches
            && match_type_pattern(*pattern.element,
                type_table_.records[actual.arguments.front().type_id()], file, parameters, captures,
                true);
    }
    if (pattern.kind == TypeExpr::Kind::Pointer || pattern.kind == TypeExpr::Kind::Slice) {
        const auto kind = pattern.kind == TypeExpr::Kind::Pointer ? HIRType::Kind::Pointer
                                                                  : HIRType::Kind::Slice;
        return actual.kind == kind && actual.read_only == pattern.read_only
            && actual.arguments.size() == 1 && pattern.element
            && match_type_pattern(*pattern.element,
                type_table_.records[actual.arguments.front().type_id()], file, parameters, captures,
                true);
    }
    if (pattern.kind == TypeExpr::Kind::Tuple) {
        if (actual.kind != HIRType::Kind::Tuple
            || (pattern.tuple_rest ? actual.arguments.size() < pattern.generic_arguments.size()
                                   : actual.arguments.size() != pattern.generic_arguments.size()))
            return false;
        for (std::size_t index = 0; index < pattern.generic_arguments.size(); ++index) {
            const auto &component = pattern.generic_arguments[index].type;
            if (!component || !actual.arguments[index].is_type()
                || !match_type_pattern(*component,
                    type_table_.records[actual.arguments[index].type_id()], file, parameters,
                    captures, true))
                return false;
        }
        if (pattern.tuple_rest && pattern.tuple_rest->binding) {
            HIRType tail;
            tail.kind = HIRType::Kind::Tuple;
            tail.arguments.assign(
                actual.arguments.begin() + static_cast<long>(pattern.generic_arguments.size()),
                actual.arguments.end());
            TypeExpr binding;
            binding.name = *pattern.tuple_rest->binding;
            binding.span = pattern.tuple_rest->span;
            return match_type_pattern(binding, tail, file, parameters, captures, true);
        }
        return true;
    }
    if (pattern.kind == TypeExpr::Kind::CFunction) {
        const auto expected = resolve_type_syntax(pattern, file, parameters);
        return type_table_.equivalent(type_table_.intern(expected), actual_id);
    }
    if (pattern.kind == TypeExpr::Kind::Named && !known_type_name(pattern) && outermost) {
        report(file, "unknown type in `is` pattern", pattern.span);
        return false;
    }
    const auto expected = resolve_type_syntax(pattern, file, parameters);
    return type_table_.equivalent(type_table_.intern(expected), actual_id);
}

GenericArgument TypeChecker::resolve_generic_syntax(const GenericArgumentSyntax &syntax,
    std::size_t file, const std::unordered_map<std::string, SymbolId> &parameters)
{
    const auto is_local_value = [&](const Expr &expression, const auto &self) -> bool {
        if (expression.kind == Expr::Kind::Name)
            return is_local_name(expression.value) || lookup_variable(expression, file) != nullptr;
        if (expression.kind == Expr::Kind::Selector && expression.children.size() == 1)
            return self(*expression.children.front(), self);
        return false;
    };
    const auto invalid_type_argument
        = [&] { return GenericArgument { type_table_.intern(unit_type()) }; };
    if (syntax.expansion) {
        if (const auto pack = generic_pack(syntax, parameters))
            return GenericArgument { *pack };
    }
    if (syntax.type && syntax.type->kind == TypeExpr::Kind::Tuple)
        return GenericArgument { type_table_.intern(
            resolve_type_syntax(*syntax.type, file, parameters)) };
    const auto expression_checkpoint = diagnostics_.checkpoint();
    if (syntax.expression)
        if (auto value = resolve_constant_syntax(*syntax.expression, file, parameters))
            return GenericArgument { substitute_constant(*value, { }) };
    if (diagnostics_.changed_since(expression_checkpoint))
        return invalid_type_argument();
    if (syntax.expression && is_local_value(*syntax.expression, is_local_value))
        return invalid_type_argument();
    if (syntax.type)
        return GenericArgument { type_table_.intern(
            resolve_type_syntax(*syntax.type, file, parameters)) };
    ConstantExpression invalid;
    invalid.kind = ConstantExpression::Kind::Invalid;
    return GenericArgument { std::move(invalid) };
}

HIRType TypeChecker::type_of(const TypeExpr &syntax) const
{
    return type_table_.records[facts_.checked_type_expressions.at(&syntax)];
}
HIRType TypeChecker::type_of(const ConstraintExpr &syntax) const
{
    return type_table_.records[facts_.checked_type_expressions.at(&syntax)];
}

std::vector<GenericArgument> TypeChecker::generic_arguments_of(
    const std::vector<GenericArgumentSyntax> &syntax) const
{
    std::vector<GenericArgument> result;
    result.reserve(syntax.size());
    for (const auto &type : syntax) {
        const auto &argument = checked_generic_arguments_.at(&type);
        if (argument.is_pack())
            result.insert(result.end(), argument.pack().begin(), argument.pack().end());
        else
            result.push_back(argument);
    }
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

HIRType TypeChecker::parameter_value_type(const Parameter &parameter, const FuncDecl *function)
{
    auto type = type_table_.intern(type_of(parameter.type));
    if (parameter.variadic && variadic_arity_) {
        std::vector<TypeId> elements;
        if (function && is_type_pack_parameter(parameter)) {
            if (const auto pack
                = effect_arguments_.packs.find(signature_type(parameter.type).parameter);
                pack != effect_arguments_.packs.end())
                for (const auto &element : pack->second)
                    elements.emplace_back(element.type_id());
        } else
            elements.assign(*variadic_arity_, type);
        facts_.parameter_packs.insert_or_assign(&parameter, std::move(elements));
    }
    facts_.parameter_value_types.insert_or_assign(&parameter, type);
    return type_table_.records[type];
}

bool TypeChecker::is_type_pack_parameter(const Parameter &parameter) const
{
    if (!parameter.variadic)
        return false;
    const auto generic = symbols_.generic_parameters.find(signature_type(parameter.type).parameter);
    return generic != symbols_.generic_parameters.end() && generic->second.variadic;
}

TypeChecker::SemanticMethod TypeChecker::method_type(const InterfaceMethod &method) const
{
    std::vector<GenericParameter> generic_parameters;
    const auto found = symbols_.parameters.find(&method);
    assert(found != symbols_.parameters.end());
    assert(found->second.size() == method.generic_parameters.size());
    for (const auto id : found->second)
        generic_parameters.push_back(symbols_.generic_parameters.at(id));
    std::vector<HIRType> uses_bounds;
    if (method.uses)
        for (const auto &effect : *method.uses)
            uses_bounds.push_back(type_of(effect));
    return { method.name, std::move(generic_parameters), parameter_types(method.parameters),
        method.return_type.has_value() ? std::optional<HIRType> { type_of(*method.return_type) }
                                       : std::nullopt,
        std::move(uses_bounds) };
}

HIRType TypeChecker::operation_result_type(const InterfaceMethod &operation) const
{
    return operation.return_type.has_value() ? type_of(*operation.return_type) : unit_type();
}

HIRType TypeChecker::function_result_type(const FuncDecl &function) const
{
    return function.return_type.has_value() ? type_of(*function.return_type) : unit_type();
}

std::vector<std::string> TypeChecker::function_type_parameter_names(const FuncDecl &function) const
{
    std::vector<std::string> result;
    const auto &parameters = symbols_.parameters.at(&function);
    const auto &scope = symbols_.scopes.at(&function);
    result.reserve(parameters.size());
    for (const auto parameter : parameters) {
        const auto name = std::ranges::find_if(
            scope, [&](const auto &entry) { return entry.second == parameter; });
        if (name != scope.end())
            result.push_back(name->first);
    }
    return result;
}

std::size_t TypeChecker::function_parameter_offset(const FuncDecl &function) const
{
    const auto &ids = symbols_.parameters.at(&function);
    return ids.size() - function.generic_parameters.size()
        - std::ranges::count_if(
            ids, [&](SymbolId id) { return symbols_.generic_parameters.at(id).implicit; });
}

void TypeChecker::bind_condition_parameters(const void *source, std::size_t file,
    const std::vector<std::optional<ConstraintExpr>> &constraints)
{
    if (constraints.empty() || condition_bindings_->bound_parameters.contains(source))
        return;
    if (!condition_bindings_->active_parameters.insert(source).second) {
        report(file, "cyclic generic parameter dependency");
        return;
    }
    const auto checkpoint = diagnostics_.checkpoint();
    const auto &ids = symbols_.parameters.at(source);
    const auto &scope = symbols_.scopes.at(source);
    for (std::size_t index = 0; index < constraints.size(); ++index)
        if (constraints[index])
            bind_bound(symbols_.generic_parameters.at(ids[index]),
                resolve_constraint(*constraints[index], file, scope));
    condition_bindings_->active_parameters.erase(source);
    if (!diagnostics_.changed_since(checkpoint))
        condition_bindings_->bound_parameters.insert(source);
}

void TypeChecker::bind_condition_type(const TypeDecl &source)
{
    const auto id = type_table_.intern(builtin_type(&source, source.name));
    if (type_table_.records[id].definition_complete || core_primitive(source))
        return;
    const auto file = type_decl_file(source);
    if (!condition_bindings_->active_types.insert(&source).second) {
        report(file, "cyclic type dependency involving `" + source.name + "`", source.span);
        return;
    }
    const auto checkpoint = diagnostics_.checkpoint();
    const auto saved_file = std::exchange(current_file_, file);
    const auto *saved_function = std::exchange(current_function_, nullptr);
    auto saved_arguments = std::exchange(effect_arguments_, { });
    const auto &scope = symbols_.scopes.at(&source);
    const auto *saved_parameters = std::exchange(constant_parameters_, &scope);
    bind_condition_parameters(&source, file, source.parameter_constraints);
    if (!diagnostics_.changed_since(checkpoint))
        define_type(&source, file);
    constant_parameters_ = saved_parameters;
    effect_arguments_ = std::move(saved_arguments);
    current_function_ = saved_function;
    current_file_ = saved_file;
    condition_bindings_->active_types.erase(&source);
}

void TypeChecker::bind_condition_layout(TypeId type)
{
    // Follow by-value dependencies of the instantiated type. Pointer and
    // slice layouts do not require the definition of their element type.
    std::unordered_set<TypeId> visited;
    const auto visit = [&](TypeId id, const auto &self) -> void {
        if (!visited.insert(id).second)
            return;
        const auto &record = type_table_.records[id];
        if (record.kind == HIRType::Kind::Array || record.kind == HIRType::Kind::Tuple) {
            for (const auto &argument : record.arguments)
                if (argument.is_type())
                    self(argument.type_id(), self);
            return;
        }
        const auto *source = declaration_for(record);
        if (!source)
            return;
        bind_condition_type(*source);
        type_table_.complete_instance(id);
        if (record.underlying)
            self(*record.underlying, self);
        if (record.enum_underlying)
            self(*record.enum_underlying, self);
        for (const auto &field : record.fields)
            self(field.type, self);
        for (const auto &variant : record.variants)
            if (variant.payload)
                self(*variant.payload, self);
    };
    visit(type, visit);
}

void TypeChecker::index_method_parameters(
    const InterfaceMethod &method, const void *owner, std::size_t file)
{
    auto scope = symbols_.scopes.at(owner);
    auto &ids = symbols_.parameters[&method];
    for (const auto &name : method.generic_parameters) {
        const auto id = symbols_.next++;
        if (!scope.emplace(name, id).second)
            report(file, "interface method type parameter conflicts with an enclosing name",
                method.span);
        ids.push_back(id);
        symbols_.generic_parameters.emplace(
            id, GenericParameter { GenericParameter::Kind::Type, id, std::nullopt });
    }
    for (std::size_t index = 0; index < ids.size(); ++index)
        symbols_.generic_parameters.at(ids[index]).variadic = method.generic_parameter_packs[index];
    symbols_.scopes.emplace(&method, std::move(scope));
}

void TypeChecker::index_parameters()
{
    for (std::size_t file = 0; file < files_.size(); ++file) {
        for (const auto &top : files_[file].declarations) {
            std::unordered_map<std::string, SymbolId> parameters;
            const auto names = std::visit(
                [](const auto &declaration) -> std::span<const std::string> {
                    if constexpr (requires { declaration.generic_parameters; })
                        return declaration.generic_parameters;
                    else
                        return declaration.parameters;
                },
                top.value);
            const auto *source = std::visit(
                [](const auto &declaration) -> const void * { return &declaration; }, top.value);
            auto &ids = symbols_.parameters[source];
            for (const auto &name : names) {
                const auto id = symbols_.next++;
                if (!parameters.emplace(name, id).second)
                    report(file, "duplicate generic parameter `" + name + "`");
                ids.push_back(id);
                symbols_.generic_parameters.emplace(
                    id, GenericParameter { GenericParameter::Kind::Type, id, std::nullopt });
            }
            const auto *type_decl = std::get_if<TypeDecl>(&top.value);
            const auto *function_decl = std::get_if<FuncDecl>(&top.value);
            if (function_decl)
                for (std::size_t index = 0;
                    index < function_decl->generic_parameter_packs.size() && index < ids.size();
                    ++index)
                    symbols_.generic_parameters.at(ids[index]).variadic
                        = function_decl->generic_parameter_packs[index];
            const auto *var_decl = std::get_if<VarDecl>(&top.value);
            if (var_decl)
                for (std::size_t index = 0;
                    index < var_decl->generic_parameter_packs.size() && index < ids.size(); ++index)
                    symbols_.generic_parameters.at(ids[index]).variadic
                        = var_decl->generic_parameter_packs[index];
            if ((type_decl != nullptr && type_decl->kind == TypeDecl::Kind::Interface)
                || (function_decl != nullptr && bool(function_decl->method_owner)))
                parameters.emplace(self_type_name, symbols_.next++);
            symbols_.scopes.emplace(source, parameters);
        }
    }
}

GenericParameter::Kind TypeChecker::classify_parameter(
    const HIRType &type, std::unordered_set<SymbolId> &active)
{
    if (type_table_.is_byte_array(type_table_.intern(type)))
        return GenericParameter::Kind::String;
    const auto *declaration = declaration_for(type);
    if (!declaration || !active.insert(type.symbol).second)
        return GenericParameter::Kind::Type;
    if (declaration->kind == TypeDecl::Kind::Alias && declaration->underlying) {
        if (declaration->underlying->terms.size() != 1)
            return GenericParameter::Kind::Type;
        auto target = resolve_type_syntax(*declaration->underlying, type_decl_file(*declaration),
            symbols_.scopes.at(declaration));
        target = TypeSubstitution(type_table_, symbols_.parameters.at(declaration), type.arguments)
                     .apply(target);
        return classify_parameter(target, active);
    }
    const auto *primitive = core_primitive(*declaration);
    if (primitive && primitive->boolean)
        return GenericParameter::Kind::Boolean;
    if (primitive && primitive->layout.scalar_signed.has_value())
        return GenericParameter::Kind::Integer;
    return GenericParameter::Kind::Type;
}

GenericParameter::Kind TypeChecker::classify_bound(const std::vector<TypeId> &bound)
{
    if (bound.size() != 1)
        return GenericParameter::Kind::Type;
    std::unordered_set<SymbolId> active;
    return classify_parameter(type_table_.records[bound.front()], active);
}

void TypeChecker::bind_bound(GenericParameter &parameter, const std::vector<TypeId> &terms)
{
    parameter.kind = classify_bound(terms);
    if (parameter.kind == GenericParameter::Kind::Type) {
        parameter.constant_type.reset();
        set_bounds(parameter.symbol, terms);
    } else {
        symbols_.bounds.erase(parameter.symbol);
        parameter.constant_type = terms.front();
    }
}

TypeId TypeChecker::member_type_id(const TypeDecl &owner, const TypeExpr &syntax)
{
    // A typeof query can force an initializer before its enum declaration is bound.
    if (!condition_bindings_
        && (!binding_syntax_ || facts_.checked_type_expressions.contains(&syntax)))
        return facts_.checked_type_expressions.at(&syntax);
    return type_table_.intern(
        resolve_type_syntax(syntax, type_decl_file(owner), symbols_.scopes.at(&owner)));
}

const HIRType &TypeChecker::member_type(const TypeDecl &owner, const TypeExpr &syntax)
{
    return type_table_.records[member_type_id(owner, syntax)];
}

void TypeChecker::define_type(const TypeDecl *source, std::size_t file)
{
    const auto checkpoint = diagnostics_.checkpoint();
    const auto &declaration_parameters = symbols_.scopes.at(source);
    const auto id = type_table_.intern(builtin_type(source, source->name));
    auto type = type_table_.records[id];
    type.declaration_kind = source->kind;
    type.c_layout = source->c_layout;
    for (const auto id : symbols_.parameters.at(source))
        type.parameters.push_back(symbols_.generic_parameters.at(id));
    symbols_.append_bounds(type.constraints, type.parameters, type_table_);
    if (source->underlying && source->underlying->terms.size() == 1) {
        const auto underlying = member_type_id(*source, source->underlying->terms.front());
        if (source->kind == TypeDecl::Kind::Enum)
            type.enum_underlying = underlying;
        else
            type.underlying = underlying;
    }
    if (declaration_alignments_.contains(source))
        type.declared_alignment = declaration_alignments_.at(source);
    else if (source->alignment) {
        type.declared_alignment
            = alignment_value(source->alignment, file, declaration_parameters, source->span);
        type.declared_alignment_expression = alignment_expression(
            resolve_constant_syntax(*source->alignment, file, declaration_parameters));
    }
    for (const auto &field : source->fields)
        type.fields.push_back(
            { 0, field.name, member_type_id(*source, field.type), field.is_private,
                field_alignments_.contains(&field) ? field_alignments_.at(&field)
                    : field.alignment
                    ? alignment_value(field.alignment, file, declaration_parameters, field.span)
                    : std::nullopt,
                field.alignment ? alignment_expression(resolve_constant_syntax(
                                      *field.alignment, file, declaration_parameters))
                                : nullptr,
                field.span });
    for (const auto &variant : source->variants) {
        HIRVariant lowered { 0, variant.name,
            variant.payload ? std::optional<TypeId> { member_type_id(*source, *variant.payload) }
                            : std::nullopt,
            std::nullopt, variant.span };
        if (const auto found = facts_.enum_variant_values.find(&variant);
            found != facts_.enum_variant_values.end())
            lowered.value = found->second;
        type.variants.push_back(std::move(lowered));
    }
    // A failed dependency may resolve in a later round. Never publish a
    // recovery type as a definition for another condition.
    if (diagnostics_.changed_since(checkpoint))
        return;
    type.definition_complete = true;
    type_table_.define(std::move(type));
}

void TypeChecker::bind_type_syntax()
{
    binding_syntax_ = true;
    struct Reset {
        bool &flag;
        ~Reset() { flag = false; }
    } reset { binding_syntax_ };
    index_parameters();
    for (std::size_t file = 0; file < files_.size(); ++file) {
        for (const auto &top : files_[file].declarations) {
            const auto *function = std::get_if<FuncDecl>(&top.value);
            if (function == nullptr || !function->method_owner)
                continue;
            const auto owner = types_.find(syntax_symbol(*function->method_owner, file));
            if (owner == types_.end())
                continue;
            const auto &owner_parameters = symbols_.parameters.at(owner->second.declaration);
            auto &function_parameters = symbols_.parameters.at(function);
            auto &function_scope = symbols_.scopes.at(function);
            for (std::size_t index = 0; index < owner_parameters.size(); ++index) {
                const auto &name = owner->second.declaration->parameters[index];
                if (const auto existing = function_scope.find(name);
                    existing != function_scope.end()
                    && existing->second != owner_parameters[index]) {
                    report(file, "owner parameter conflicts with a method binding",
                        function->method_owner->span);
                    continue;
                }
                function_scope.insert_or_assign(name, owner_parameters[index]);
            }
            function_parameters.insert(
                function_parameters.begin(), owner_parameters.begin(), owner_parameters.end());
        }
    }
    for (const auto &file : files_) {
        for (const auto &top : file.declarations) {
            const auto *type = std::get_if<TypeDecl>(&top.value);
            const auto *effect = std::get_if<EffectDecl>(&top.value);
            if ((!type || type->kind != TypeDecl::Kind::Interface) && !effect)
                continue;
            const void *declaration = effect ? static_cast<const void *>(effect) : type;
            const auto &operations = effect ? effect->operations : type->interface_methods;
            for (const auto &method : operations)
                index_method_parameters(method, declaration, file.file_index);
        }
    }
    // A method's parameter IDs start with the enclosing type's parameters.
    // Its constraint list describes only the parameters declared by the method.
    const auto declared_parameters = [&](const auto &declaration) {
        const auto &ids = symbols_.parameters.at(&declaration);
        return std::span { ids }.last(declaration.parameter_constraints.size());
    };
    for (std::size_t file = 0; file < files_.size(); ++file) {
        for (const auto &top : files_[file].declarations) {
            std::visit(
                [&](const auto &declaration) {
                    {
                        const auto &constraints
                            = [&]() -> const std::vector<std::optional<ConstraintExpr>> & {
                            return declaration.parameter_constraints;
                        }();
                        const auto ids = declared_parameters(declaration);
                        for (std::size_t index = 0; index < constraints.size(); ++index) {
                            if (!constraints[index])
                                continue;
                            if constexpr (std::is_same_v<std::decay_t<decltype(declaration)>,
                                              FuncDecl>)
                                if (index < declaration.generic_parameter_packs.size()
                                    && declaration.generic_parameter_packs[index])
                                    continue;
                            symbols_.generic_parameters[ids[index]].kind
                                = classify_bound(resolve_constraint(
                                    *constraints[index], file, symbols_.scopes.at(&declaration)));
                        }
                    }
                },
                top.value);
        }
    }
    for (const auto &file : files_) {
        for (const auto &top : file.declarations) {
            const auto *type = std::get_if<TypeDecl>(&top.value);
            const auto *effect = std::get_if<EffectDecl>(&top.value);
            if ((!type || type->kind != TypeDecl::Kind::Interface) && !effect)
                continue;
            const auto &operations = effect ? effect->operations : type->interface_methods;
            for (const auto &method : operations) {
                const auto &ids = symbols_.parameters.at(&method);
                const auto &scope = symbols_.scopes.at(&method);
                for (std::size_t index = 0; index < method.parameter_constraints.size(); ++index) {
                    if (!method.parameter_constraints[index])
                        continue;
                    symbols_.generic_parameters.at(ids[index]).kind
                        = classify_bound(resolve_constraint(
                            *method.parameter_constraints[index], file.file_index, scope));
                }
            }
        }
    }
    for (const auto &file : files_) {
        for (const auto &top : file.declarations) {
            const auto *type = std::get_if<TypeDecl>(&top.value);
            const auto *effect = std::get_if<EffectDecl>(&top.value);
            if ((!type || type->kind != TypeDecl::Kind::Interface) && !effect)
                continue;
            const auto &operations = effect ? effect->operations : type->interface_methods;
            for (const auto &method : operations) {
                const auto &ids = symbols_.parameters.at(&method);
                const auto &scope = symbols_.scopes.at(&method);
                for (std::size_t index = 0; index < method.parameter_constraints.size(); ++index) {
                    if (!method.parameter_constraints[index])
                        continue;
                    auto &parameter = symbols_.generic_parameters.at(ids[index]);
                    if (parameter.kind != GenericParameter::Kind::Type)
                        bind_bound(parameter,
                            resolve_constraint(
                                *method.parameter_constraints[index], file.file_index, scope));
                }
            }
        }
    }
    for (const auto &file : files_) {
        for (const auto &top : file.declarations) {
            const auto *type = std::get_if<TypeDecl>(&top.value);
            const auto *effect = std::get_if<EffectDecl>(&top.value);
            if ((!type || type->kind != TypeDecl::Kind::Interface) && !effect)
                continue;
            const auto &operations = effect ? effect->operations : type->interface_methods;
            for (const auto &method : operations) {
                const auto &ids = symbols_.parameters.at(&method);
                const auto &scope = symbols_.scopes.at(&method);
                for (std::size_t index = 0; index < method.parameter_constraints.size(); ++index)
                    if (method.parameter_constraints[index])
                        bind_bound(symbols_.generic_parameters.at(ids[index]),
                            resolve_constraint(
                                *method.parameter_constraints[index], file.file_index, scope));
            }
        }
    }
    // Bind scalar bounds before any signature refers to a value parameter.
    for (std::size_t file = 0; file < files_.size(); ++file) {
        for (const auto &top : files_[file].declarations) {
            std::visit(
                [&](const auto &declaration) {
                    {
                        const auto ids = declared_parameters(declaration);
                        for (std::size_t index = 0;
                            index < declaration.parameter_constraints.size(); ++index) {
                            const auto &syntax = declaration.parameter_constraints[index];
                            auto &parameter = symbols_.generic_parameters.at(ids[index]);
                            if (syntax && parameter.kind != GenericParameter::Kind::Type)
                                bind_bound(parameter,
                                    resolve_constraint(
                                        *syntax, file, symbols_.scopes.at(&declaration)));
                        }
                    }
                },
                top.value);
        }
    }
    for (std::size_t file = 0; file < files_.size(); ++file) {
        for (const auto &top : files_[file].declarations) {
            std::visit(
                [&](const auto &declaration) {
                    {
                        const auto ids = declared_parameters(declaration);
                        for (std::size_t i = 0; i < declaration.parameter_constraints.size(); ++i)
                            if (declaration.parameter_constraints[i])
                                bind_bound(symbols_.generic_parameters.at(ids[i]),
                                    resolve_constraint(*declaration.parameter_constraints[i], file,
                                        symbols_.scopes.at(&declaration)));
                    }
                },
                top.value);
        }
    }
    for (std::size_t file = 0; file < files_.size(); ++file) {
        for (const auto &instance : files_[file].instances) {
            auto &scope = symbols_.scopes[instance.get()];
            auto &ids = symbols_.parameters[instance.get()];
            const bool explicit_parameters = !instance->generic_parameters.empty();
            for (std::size_t index = 0; index < instance->generic_parameters.size(); ++index) {
                const auto &name = instance->generic_parameters[index];
                const auto id = symbols_.next++;
                if (name == self_type_name || !scope.emplace(name, id).second) {
                    report(file, "duplicate instance parameter `" + name + "`", instance->span);
                    continue;
                }
                const bool pack = instance->generic_parameter_packs[index];
                ids.push_back(id);
                symbols_.generic_parameters.emplace(
                    id, GenericParameter { GenericParameter::Kind::Type, id, std::nullopt, pack });
            }
            for (std::size_t index = 0;
                index < std::min(ids.size(), instance->parameter_constraints.size()); ++index) {
                const auto &syntax = instance->parameter_constraints[index];
                if (!syntax)
                    continue;
                auto &parameter = symbols_.generic_parameters.at(ids[index]);
                const auto terms = resolve_constraint(*syntax, file, scope);
                for (auto term : terms)
                    validate_pack_use(
                        type_table_.records[term], file, syntax->span, parameter.symbol);
                bind_bound(parameter, terms);
                if (parameter.variadic && parameter.kind != GenericParameter::Kind::Type)
                    report(
                        file, "instance type pack requires an interface constraint", syntax->span);
            }
            const auto owner_type = resolve_type_syntax(instance->target, file, scope);
            if (!ids.empty() && symbols_.generic_parameters.at(ids.back()).variadic
                && !owner_type.tuple_pack)
                report(file, "instance type pack must expand at the end of its tuple target",
                    instance->target.span);
            const auto *owner = declaration_for(owner_type);
            if (owner && !explicit_parameters) {
                const auto &owner_ids = symbols_.parameters.at(owner);
                for (std::size_t i = 0;
                    i < std::min(owner_ids.size(), instance->target.generic_arguments.size());
                    ++i) {
                    const auto &argument = instance->target.generic_arguments[i];
                    if (!argument.type || argument.type->kind != TypeExpr::Kind::Named
                        || !argument.type->generic_arguments.empty()
                        || argument.type->qualifier.has_value())
                        continue;
                    const auto resolved = resolve_type_syntax(*argument.type, file, { });
                    if (resolved.symbol || resolved.effect_declaration
                        || scope.contains(argument.type->name))
                        continue;
                    const auto id = symbols_.next++;
                    auto parameter = symbols_.generic_parameters.at(owner_ids[i]);
                    parameter.symbol = id;
                    symbols_.generic_parameters.emplace(id, parameter);
                    scope.emplace(argument.type->name, id);
                    ids.push_back(id);
                }
            }
            scope.emplace(self_type_name, symbols_.next++);
            if (owner && !explicit_parameters && !owner->parameters.empty()) {
                const auto target = resolve_type_syntax(instance->target, file, scope);
                TypeSubstitution substitution(
                    type_table_, symbols_.parameters.at(owner), target.arguments);
                for (std::size_t i = 0; i
                    < std::min(owner->parameters.size(), instance->target.generic_arguments.size());
                    ++i) {
                    const auto &argument = instance->target.generic_arguments[i];
                    const auto &parameter
                        = symbols_.generic_parameters.at(symbols_.parameters.at(owner)[i]);
                    if (argument.type && scope.contains(argument.type->name)) {
                        auto &copy = symbols_.generic_parameters.at(scope.at(argument.type->name));
                        if (parameter.constant_type)
                            copy.constant_type = substitution.apply(*parameter.constant_type);
                        else {
                            std::vector<TypeId> terms;
                            for (auto b : bounds(parameter.symbol).interfaces())
                                terms.push_back(substitution.apply(b.interface));
                            set_bounds(copy.symbol, terms);
                        }
                    }
                }
            }
            for (const auto &top : files_[file].members(*instance)) {
                const auto *function = &std::get<FuncDecl>(top.value);
                if (owner_type.tuple_pack)
                    conditional_functions_.insert(function);
                auto function_scope = scope;
                const auto method_ids = symbols_.parameters.at(function);
                for (std::size_t index = 0; index < function->generic_parameters.size(); ++index) {
                    const auto &name = function->generic_parameters[index];
                    if (!function_scope.emplace(name, method_ids[index]).second)
                        report(file,
                            "instance method type parameter conflicts with an enclosing name",
                            index < function->parameter_spans.size()
                                ? function->parameter_spans[index]
                                : function->span);
                }
                symbols_.scopes[function] = std::move(function_scope);
                auto &function_ids = symbols_.parameters[function];
                function_ids.insert(function_ids.begin(), ids.begin(), ids.end());
            }
            const auto target = explicit_parameters
                ? owner_type
                : resolve_type_syntax(instance->target, file, scope);
            facts_.checked_type_expressions[&instance->target] = type_table_.intern(target);
            facts_.checked_type_expressions[&instance->contract] = type_table_.intern(
                bind_self(resolve_type_syntax(instance->contract, file, scope), target));
        }
    }
    const auto saved_file = current_file_;
    const auto *saved_function = current_function_;
    for (std::size_t file = 0; file < files_.size(); ++file) {
        current_file_ = file;
        for (const auto &top : files_[file].declarations) {
            if (std::holds_alternative<VarDecl>(top.value))
                continue;
            const auto *source = std::visit(
                [](const auto &declaration) -> const void * { return &declaration; }, top.value);
            const auto &parameters = symbols_.scopes.at(source);
            const auto &ids = symbols_.parameters.at(source);
            const auto *function_decl = std::get_if<FuncDecl>(&top.value);
            current_function_ = function_decl;
            std::optional<HIRType> owner;
            bool body_syntax = false;
            std::unordered_set<SymbolId> used_generic_parameters;
            const auto mark_parameter_uses = [&](const auto &node, const auto &self) -> void {
                if constexpr (std::is_same_v<std::decay_t<decltype(node)>, TypeExpr>) {
                    if (const auto found = parameters.find(node.name);
                        !node.qualifier && found != parameters.end())
                        used_generic_parameters.insert(found->second);
                    for (const auto &argument : node.generic_arguments)
                        self(argument, self);
                    if (node.element)
                        self(*node.element, self);
                    if (node.array_length)
                        self(*node.array_length, self);
                    if (node.queried_expression)
                        self(*node.queried_expression, self);
                    if (node.queried_type)
                        self(*node.queried_type, self);
                } else if constexpr (std::is_same_v<std::decay_t<decltype(node)>,
                                         GenericArgumentSyntax>) {
                    if (node.type)
                        self(*node.type, self);
                    if (node.expression)
                        self(*node.expression, self);
                } else {
                    if (node.kind == Expr::Kind::Name)
                        if (const auto found = parameters.find(node.value);
                            found != parameters.end())
                            used_generic_parameters.insert(found->second);
                    for (const auto &child : node.children)
                        self(*child, self);
                    // Calls keep both parses of each argument. Their children hold
                    // the expression parse, or a TypeConstructor when only a type
                    // parse exists, so don't also walk the alternate syntax here.
                    if (node.kind != Expr::Kind::Call)
                        for (const auto &argument : node.generic_arguments)
                            self(argument, self);
                    if (node.type_expression)
                        self(*node.type_expression, self);
                }
            };
            const auto bind = [&](const auto &syntax, const auto &self) -> void {
                if constexpr (std::is_same_v<std::decay_t<decltype(syntax)>, ConstraintExpr>) {
                    for (const auto &term : syntax.terms)
                        self(term, self);
                    if (body_syntax || syntax.inferred_length())
                        return;
                    if (syntax.terms.size() == 1)
                        facts_.checked_type_expressions.insert_or_assign(
                            &syntax, facts_.checked_type_expressions.at(&syntax.terms.front()));
                } else {
                    mark_parameter_uses(syntax, mark_parameter_uses);
                    if constexpr (std::is_same_v<std::decay_t<decltype(syntax)>,
                                      GenericArgumentSyntax>) {
                        if (!body_syntax)
                            checked_generic_arguments_.insert_or_assign(
                                &syntax, resolve_generic_syntax(syntax, file, parameters));
                    } else {
                        for (const auto &argument : syntax.generic_arguments)
                            self(argument, self);
                        if (syntax.element)
                            self(*syntax.element, self);
                        if (body_syntax || syntax.omitted_array_length)
                            return;
                        if (facts_.checked_type_expressions.contains(&syntax))
                            return;
                        auto type = resolve_type_syntax(syntax, file, parameters);
                        if (owner)
                            type = bind_self(type, *owner);
                        facts_.checked_type_expressions.insert_or_assign(
                            &syntax, type_table_.intern(type));
                    }
                }
            };
            const auto expression
                = [&](const Expr &node, const auto &self, const auto &statement) -> void {
                if (function_decl && node.kind == Expr::Kind::Name)
                    mark_parameter_uses(node, mark_parameter_uses);
                if (function_decl != nullptr && node.kind == Expr::Kind::Call
                    && node.children.size() == 2 && node.children.front()->kind == Expr::Kind::Name
                    && (node.children.front()->value == "sizeof"
                        || node.children.front()->value == "alignof")) {
                    const auto &argument = *node.children.back();
                    if (argument.type_expression)
                        bind(*argument.type_expression, bind);
                    else if (const auto type = type_from_syntax(argument); type.has_value())
                        mark_parameter_uses(*type, mark_parameter_uses);
                }
                if (node.kind != Expr::Kind::Call)
                    for (const auto &type : node.generic_arguments)
                        bind(type, bind);
                if (node.type_expression.has_value())
                    bind(*node.type_expression, bind);
                for (const auto &child : node.children)
                    self(*child, self, statement);
                if (node.handler)
                    self(*node.handler, self, statement);
                for (const auto &body : node.body)
                    statement(*body, statement, self);
            };
            const auto statement
                = [&](const Stmt &node, const auto &self, const auto &expression) -> void {
                if (node.declaration) {
                    if (node.declaration->declared_type)
                        bind(*node.declaration->declared_type, bind);
                    if (node.declaration->expression)
                        expression(*node.declaration->expression, expression, self);
                }
                if (node.pattern.has_value() && node.pattern->enum_type.has_value())
                    bind(*node.pattern->enum_type, bind);
                if (node.expression)
                    expression(*node.expression, expression, self);
                if (node.second_expression)
                    expression(*node.second_expression, expression, self);
                for (const auto &body : node.body)
                    self(*body, self, expression);
                for (const auto &body : node.else_body)
                    self(*body, self, expression);
                for (const auto &clause : node.cases) {
                    if (clause.pattern && clause.pattern->enum_type)
                        bind(*clause.pattern->enum_type, bind);
                    if (clause.value)
                        expression(*clause.value, expression, self);
                    for (const auto &body : clause.body)
                        self(*body, self, expression);
                }
            };
            const auto bind_interface_method = [&](const InterfaceMethod &method) {
                const auto &method_scope = symbols_.scopes.at(&method);
                const auto &method_ids = symbols_.parameters.at(&method);
                for (std::size_t index = 0; index < method.parameter_constraints.size(); ++index) {
                    if (!method.parameter_constraints[index])
                        continue;
                    auto &parameter = symbols_.generic_parameters.at(method_ids[index]);
                    bind_bound(parameter,
                        resolve_constraint(
                            *method.parameter_constraints[index], file, method_scope));
                }
                for (const auto &parameter : method.parameters) {
                    if (parameter.is_const)
                        report(file,
                            "const parameters are not supported in interface or effect operations",
                            parameter.span);
                    facts_.checked_type_expressions.insert_or_assign(&parameter.type,
                        type_table_.intern(
                            resolve_type_syntax(parameter.type, file, method_scope)));
                    parameter_value_type(parameter);
                }
                if (method.return_type.has_value())
                    facts_.checked_type_expressions.insert_or_assign(&*method.return_type,
                        type_table_.intern(
                            resolve_type_syntax(*method.return_type, file, method_scope)));
                if (method.uses)
                    for (const auto &effect : *method.uses)
                        facts_.checked_type_expressions.insert_or_assign(&effect,
                            type_table_.intern(resolve_type_syntax(effect, file, method_scope)));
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
                    bind_interface_method(item);
                for (const auto &embedded : type->embedded_interfaces)
                    bind(embedded, bind);
            } else if (const auto *function = std::get_if<FuncDecl>(&top.value)) {
                for (const auto &constraint : function->parameter_constraints)
                    if (constraint.has_value())
                        bind(*constraint, bind);
                const auto generic_offset = ids.size() - function->generic_parameters.size();
                for (std::size_t index = 0;
                    index < function->parameter_constraints.size() && index < ids.size(); ++index) {
                    if (!function->parameter_constraints[index])
                        continue;
                    const auto id = ids[generic_offset + index];
                    auto &parameter = symbols_.generic_parameters.at(id);
                    const auto &syntax = *function->parameter_constraints[index];
                    const auto terms = checked_constraint(syntax);
                    for (auto term : terms)
                        validate_pack_use(type_table_.records[term], file, syntax.span, id);
                    bind_bound(parameter, terms);
                }
                if (function->instance) {
                    owner = type_of(function->instance->target);
                } else if (function->method_owner) {
                    // Method parameters cannot shadow the enclosing declaration's identity.
                    owner = resolve_type_syntax(*function->method_owner, file, { });
                    if (const auto *declaration = declaration_for(*owner)) {
                        for (const auto parameter : symbols_.parameters.at(declaration)) {
                            const auto &generic = symbols_.generic_parameters.at(parameter);
                            if (generic.kind == GenericParameter::Kind::Type) {
                                HIRType argument;
                                argument.parameter = parameter;
                                owner->arguments.emplace_back(type_table_.intern(argument));
                            } else {
                                auto argument = ConstantExpression::parameter_value(parameter);
                                if (generic.kind == GenericParameter::Kind::String) {
                                    argument.string_type = true;
                                    argument.result_type = generic.constant_type;
                                } else if (generic.kind == GenericParameter::Kind::Integer
                                    && generic.constant_type)
                                    argument.integer_type = constant_integer_type(
                                        type_table_.records[*generic.constant_type]);
                                owner->arguments.emplace_back(std::move(argument));
                            }
                        }
                    }
                    facts_.checked_type_expressions.insert_or_assign(
                        function->method_owner.get(), type_table_.intern(*owner));
                }
                for (const auto &parameter : function->parameters) {
                    bind(parameter.type, bind);
                    if (parameter.type.terms.size() == 1)
                        parameter_value_type(parameter, function);
                }
                for (std::size_t index = 0;
                    index < function->parameter_constraints.size() && index < ids.size(); ++index)
                    if (function->parameter_constraints[index].has_value()
                        && symbols_.generic_parameters.at(ids[generic_offset + index]).kind
                            == GenericParameter::Kind::Type)
                        used_generic_parameters.insert(ids[generic_offset + index]);
                if (function->return_type.has_value())
                    bind(*function->return_type, bind);
                if (function->uses.has_value())
                    for (const auto &effect : *function->uses)
                        bind(effect, bind);
                body_syntax = true;
                for (const auto &body : function->body)
                    statement(*body, statement, expression);
                const std::unordered_set<std::string> unique_parameters(
                    function->generic_parameters.begin(), function->generic_parameters.end());
                if (unique_parameters.size() == function->generic_parameters.size()) {
                    for (std::size_t index = 0; index < function->generic_parameters.size();
                        ++index) {
                        if (used_generic_parameters.contains(ids[generic_offset + index]))
                            continue;
                        const auto span = index < function->parameter_spans.size()
                            ? function->parameter_spans[index]
                            : function->span;
                        report(file,
                            std::string(
                                symbols_.generic_parameters.at(ids[generic_offset + index]).kind
                                        == GenericParameter::Kind::Type
                                    ? "unused type parameter '"
                                    : "unused constant parameter '")
                                + function->generic_parameters[index] + "'",
                            span);
                    }
                }
            } else if (const auto *effect = std::get_if<EffectDecl>(&top.value)) {
                for (const auto &constraint : effect->parameter_constraints)
                    if (constraint)
                        bind(*constraint, bind);
                for (const auto &operation : effect->operations)
                    bind_interface_method(operation);
            }
            current_function_ = saved_function;
        }
    }
    current_file_ = saved_file;
    current_function_ = saved_function;
    if (!diagnostics_.empty())
        return;
    // Expand bounds after all alias targets are bound, independent of declaration order.
    for (auto &[symbol, group] : symbols_.bounds) {
        std::vector<TypeId> terms;
        for (auto b : group.interfaces())
            terms.push_back(b.interface);
        set_bounds(symbol, expand_constraint(terms));
    }
    for (const auto &file : files_) {
        for (const auto &top : file.declarations) {
            const auto *source = std::get_if<TypeDecl>(&top.value);
            if (source == nullptr)
                continue;
            define_type(source, file.file_index);
        }
    }
    // Resolve aliases before interpreting direct interface annotations as constraints.
    for (const auto &file : files_) {
        for (const auto &top : file.declarations) {
            const auto *function = std::get_if<FuncDecl>(&top.value);
            if (!function)
                continue;
            for (const auto &parameter : function->parameters) {
                const auto bound = checked_constraint(parameter.type);
                if (bound.size() != 1 && parameter.is_const) {
                    report(file.file_index,
                        "const parameter requires an integer, bool, or fixed byte-array type",
                        parameter.span);
                    continue;
                }
                if (parameter.is_const) {
                    if (function->instance || function->external_symbol
                        || function->export_symbol) {
                        report(file.file_index,
                            "const parameters require an ordinary function or type-owned method",
                            parameter.span);
                        continue;
                    }
                    std::unordered_set<SymbolId> active;
                    GenericParameter generic;
                    const auto declared_type = type_of(parameter.type);
                    generic.kind = classify_parameter(resolve_alias(declared_type), active);
                    if (generic.kind == GenericParameter::Kind::Type) {
                        report(file.file_index,
                            "const parameter requires an integer, bool, or fixed byte-array type",
                            parameter.type.span);
                        continue;
                    }
                    if (parameter.variadic) {
                        report(
                            file.file_index, "const parameters cannot be variadic", parameter.span);
                        continue;
                    }
                    generic.symbol = symbols_.next++;
                    generic.constant_type = resolved_type_id(declared_type);
                    generic.implicit = true;
                    symbols_.generic_parameters.emplace(generic.symbol, generic);
                    symbols_.parameters.at(function).push_back(generic.symbol);
                    symbols_.constant_parameters.emplace(&parameter, generic.symbol);
                    if (!symbols_.scopes.at(function)
                            .emplace(parameter.name, generic.symbol)
                            .second)
                        report(file.file_index,
                            "const parameter conflicts with a generic parameter", parameter.span);
                    continue;
                }
                if (bound.size() == 1 && !interface_constraint(type_table_.records[bound.front()]))
                    continue;
                validate_constraint(
                    parameter.type, file.file_index, function_type_parameter_names(*function));
                GenericParameter generic;
                generic.symbol = symbols_.next++;
                set_bounds(generic.symbol, expand_constraint(bound));
                generic.variadic = parameter.variadic;
                generic.implicit = true;
                symbols_.generic_parameters.emplace(generic.symbol, generic);
                symbols_.parameters.at(function).push_back(generic.symbol);
                const auto name = std::format("$parameter{}", generic.symbol);
                symbols_.scopes.at(function).emplace(name, generic.symbol);
                HIRType type;
                type.parameter = generic.symbol;
                type.name = name;
                type.span = parameter.type.span;
                facts_.checked_type_expressions.insert_or_assign(
                    &parameter.type, type_table_.intern(type));
                parameter_value_type(parameter, function);
            }
        }
    }
}

HIRValueCategory TypeChecker::classify_expression_category(
    const Expr &expression, const HIRType &type, const CheckedExpressions &facts) const
{
    if (const auto found = facts.resolved_expressions.find(&expression);
        found != facts.resolved_expressions.end()
        && (found->second.constant || found->second.function
            || found->second.property_projection.has_value()))
        return HIRValueCategory::Value;
    if (expression.kind == Expr::Kind::Bracket && !expression.children.empty()) {
        const auto &base = *expression.children.front();
        const auto found = facts.expression_types.find(&base);
        if (found != facts.expression_types.end()) {
            const auto &owner = type_table_.records[type_table_.resolve_alias(found->second)];
            if (owner.kind == HIRType::Kind::Tuple || owner.is_newtype())
                return classify_expression_category(base, owner, facts);
        }
    }
    const bool enum_variant = enum_variant_expressions_.contains(&expression);
    const auto resolved = facts.resolved_expressions.find(&expression);
    const bool is_location
        = (resolved != facts.resolved_expressions.end() && resolved->second.global)
        || (resolved != facts.resolved_expressions.end() && resolved->second.constant_binding)
        || local_value_expressions_.contains(&expression)
        || (expression.kind == Expr::Kind::Selector && !enum_variant)
        || expression.kind == Expr::Kind::Bracket
        || (expression.kind == Expr::Kind::Unary
            && expression.syntax_operator == SyntaxOperator::Dereference);
    if (expression.kind == Expr::Kind::Selector && !expression.children.empty()) {
        const auto base = facts.expression_types.find(expression.children.front().get());
        if (base != facts.expression_types.end()) {
            auto id = type_table_.resolve_alias(base->second);
            while (type_table_.records[id].kind == HIRType::Kind::Pointer)
                id = type_table_.resolve_alias(type_table_.records[id].arguments.front().type_id());
            if (type_table_.records[id].kind == HIRType::Kind::Slice)
                return HIRValueCategory::Value;
        }
    }
    if (type.kind == HIRType::Kind::Never)
        return HIRValueCategory::Never;
    if (is_location)
        return HIRValueCategory::Location;
    return HIRValueCategory::Value;
}

void TypeChecker::report(std::size_t file_index, std::string message, SourceSpan span)
{
    if (span.end_offset <= span.begin_offset)
        span = active_span_;
    diagnostics_.emit(file_index, span, std::move(message));
}

void TypeChecker::report(
    std::size_t file_index, DiagnosticCode code, SourceSpan span, DiagnosticArguments arguments)
{
    if (span.end_offset <= span.begin_offset)
        span = active_span_;
    diagnostics_.emit(file_index, span, code, std::move(arguments));
}

void TypeChecker::report_type_mismatch(std::size_t file_index, std::string_view context,
    const HIRType &expected, const HIRType &actual, SourceSpan span)
{
    report(file_index,
        std::format("{} type mismatch: expected `{}`, got `{}`", context,
            type_table_.display(type_table_.intern(expected)),
            type_table_.display(type_table_.intern(actual))),
        span);
}

TypeChecker::ModuleId TypeChecker::module_key(std::size_t file_index) const
{
    return file_index < file_modules_.size() ? file_modules_[file_index] : invalid_module;
}

TypeChecker::SymbolKey TypeChecker::symbol_key(std::string_view name, std::size_t file) const
{
    if (file < imported_symbols_.size()) {
        const auto found = imported_symbols_[file].find(std::string(name));
        if (found != imported_symbols_[file].end()
            && !std::holds_alternative<ImportedVariant>(found->second.target)
            && !std::holds_alternative<ImportedEffectOperation>(found->second.target))
            return found->second.key;
    }
    return local_symbol_key(name, file);
}

TypeChecker::SymbolKey TypeChecker::module_symbol_key(ModuleId module, std::string_view name)
{
    return { module, std::string(name) };
}

TypeChecker::SymbolKey TypeChecker::qualified_symbol(
    std::string_view qualifier, std::string_view name, std::size_t file) const
{
    if (file < module_aliases_.size()) {
        const auto module = module_aliases_[file].find(std::string(qualifier));
        if (module != module_aliases_[file].end())
            return module_symbol_key(module->second, name);
    }
    return { invalid_module, std::string(name) };
}

TypeChecker::SymbolTarget TypeChecker::lookup_symbol(const SymbolKey &key) const
{
    if (const auto found = types_.find(key); found != types_.end())
        return &found->second;
    if (const auto found = effects_.find(key); found != effects_.end())
        return &found->second;
    if (const auto found = functions_.find(key); found != functions_.end())
        return &found->second;
    if (const auto found = globals_.find(key); found != globals_.end())
        return &found->second;
    if (const auto found = constant_bindings_.find(key); found != constant_bindings_.end())
        return &found->second;
    return nullptr;
}

TypeChecker::ModuleMemberResolution TypeChecker::resolve_module_member(
    const SymbolKey &key, std::size_t file) const
{
    ModuleMemberResolution result;
    if (key.module == invalid_module)
        return result;
    result.target = lookup_symbol(key);
    result.state = std::visit(
        [&](const auto &target) {
            if constexpr (std::is_same_v<std::decay_t<decltype(target)>, std::nullptr_t>)
                return ModuleMemberResolution::State::Missing;
            else
                return target->declaration->is_private && module_key(file) != key.module
                    ? ModuleMemberResolution::State::Private
                    : ModuleMemberResolution::State::Found;
        },
        result.target);
    return result;
}

// Consult excluded declarations only after normal lookup fails. They never
// shadow a binding or participate in method selection.
bool TypeChecker::diagnose_test_only(
    const SymbolKey &key, std::size_t file, SourceSpan span, std::string_view owner)
{
    for (const auto &function : excluded_functions_) {
        if (function.key != key || function.owner != owner
            || (function.is_private && module_key(file) != key.module))
            continue;
        report(file,
            std::format("test-only {} `{}` is unavailable outside test mode",
                owner.empty() ? "function" : "method", key.name),
            span);
        return true;
    }
    return false;
}

bool TypeChecker::diagnose_test_method(const HIRType &receiver, const Expr &selector)
{
    const auto *owner = type_ref(resolve_alias(receiver));
    return owner
        && diagnose_test_only(local_symbol_key(selector.value, owner->file_index), current_file_,
            selector.span, owner->declaration->name);
}

void TypeChecker::report_unresolved_name(const std::string &name, SourceSpan span)
{
    if (!diagnose_test_only(local_symbol_key(name, current_file_), current_file_, span))
        report(current_file_, "unresolved name `" + name + "`", span);
}

bool TypeChecker::check_module_member(const ModuleMemberResolution &member,
    std::string_view qualifier, std::string_view name, std::size_t file, SourceSpan span)
{
    if (member.state == ModuleMemberResolution::State::Missing) {
        if (diagnose_test_only(qualified_symbol(qualifier, name, file), file, span))
            return false;
        report(file,
            "module `" + std::string(qualifier) + "` has no member `" + std::string(name) + "`",
            span);
        return false;
    }
    if (member.state == ModuleMemberResolution::State::Private) {
        report(file, "member `" + std::string(qualifier) + "." + std::string(name) + "` is private",
            span);
        return false;
    }
    return true;
}

bool TypeChecker::check_member_reference(const Expr &expression, std::size_t file)
{
    const auto &reference = expression.reference();
    if (reference.kind == Expr::Kind::StructLiteral && reference.qualifier)
        return check_module_member(
            resolve_module_member(
                qualified_symbol(*reference.qualifier, reference.value, file), file),
            *reference.qualifier, reference.value, file, reference.span);
    if (reference.kind != Expr::Kind::Selector || reference.children.size() != 1)
        return true;
    const auto &base = *reference.children.front();
    if (!check_member_reference(base, file))
        return false;
    return check_module_member(resolve_selector(reference, file).module_member, base.value,
        reference.value, file, reference.span);
}

TypeChecker::SymbolKey TypeChecker::syntax_symbol(const TypeExpr &syntax, std::size_t file) const
{
    return syntax.qualifier ? qualified_symbol(*syntax.qualifier, syntax.name, file)
                            : symbol_key(syntax.name, file);
}

std::optional<TypeChecker::SymbolKey> TypeChecker::expression_symbol(
    const Expr &expression, std::size_t file) const
{
    const auto &node = expression.reference();
    if (node.kind == Expr::Kind::StructLiteral)
        return node.qualifier ? qualified_symbol(*node.qualifier, node.value, file)
                              : symbol_key(node.value, file);
    if (node.kind == Expr::Kind::Name) {
        if (file == current_file_ && !binding_syntax_ && is_local_name(node.value))
            return std::nullopt;
        return symbol_key(node.value, file);
    }
    if (node.kind != Expr::Kind::Selector || node.children.size() != 1)
        return std::nullopt;
    const auto &base = *node.children.front();
    if (base.kind != Expr::Kind::Name
        || (file == current_file_ && !binding_syntax_ && is_local_name(base.value)))
        return std::nullopt;
    return qualified_symbol(base.value, node.value, file);
}

const TypeChecker::FunctionRef *TypeChecker::effect_member(std::string_view name) const
{
    if (!current_function_ || !current_function_->instance)
        return nullptr;
    const auto owner = effect_owners_.find(current_function_->instance.get());
    if (owner == effect_owners_.end())
        return nullptr;
    const auto &members = effect_implementations_[owner->second].members;
    const auto member = members.find(std::string(name));
    return member == members.end() ? nullptr : &member->second;
}

const TypeChecker::FunctionRef *TypeChecker::lookup_callee(
    const Expr &callee, std::size_t file) const
{
    if (!callee.generated_target)
        return lookup_function(callee.value, file);
    const auto &target
        = std::get<FuncDecl>(files_[file].declarations.at(*callee.generated_target).value);
    return &function_sources_.at(symbols_.functions.at(&target));
}

const TypeChecker::FunctionRef *TypeChecker::lookup_function(
    std::string_view name, std::size_t file) const
{
    if (const auto *member = effect_member(name))
        return member;
    const auto found = functions_.find(symbol_key(name, file));
    return found == functions_.end() ? nullptr : &found->second;
}

TypeChecker::SymbolKey TypeChecker::local_symbol_key(
    std::string_view name, std::size_t file_index) const
{
    return module_symbol_key(module_key(file_index), name);
}

const TypeChecker::TypeRef *TypeChecker::lookup_type(std::string_view name, std::size_t file) const
{
    const auto local = types_.find(symbol_key(name, file));
    if (local != types_.end())
        return &local->second;
    const auto core = types_.find(module_symbol_key(core_module, name));
    return core != types_.end() && core_primitive(*core->second.declaration) ? &core->second
                                                                             : nullptr;
}

const TypeChecker::TypeRef *TypeChecker::lookup_type(const TypeExpr &syntax, std::size_t file) const
{
    if (!syntax.qualifier)
        return lookup_type(syntax.name, file);
    return resolve_module_member(syntax_symbol(syntax, file), file).get<TypeRef>();
}

const TypeChecker::TypeRef *TypeChecker::lookup_type(const Expr &syntax, std::size_t file) const
{
    const auto &reference = syntax.reference();
    if (reference.kind == Expr::Kind::Selector) {
        const auto &member = resolve_selector(reference, file).module_member;
        if (member.state != ModuleMemberResolution::State::NotModule)
            return member.get<TypeRef>();
    }
    const auto key = expression_symbol(syntax, file);
    if (!key)
        return nullptr;
    const auto found = types_.find(*key);
    if (found != types_.end())
        return &found->second;
    const auto &node = syntax.reference();
    return node.kind == Expr::Kind::Name ? lookup_type(node.value, file) : nullptr;
}

const TypeChecker::TypeRef *TypeChecker::type_ref(const HIRType &type) const
{
    if (type.kind == HIRType::Kind::Pointer && type.arguments.size() == 1)
        return type_ref(type_table_.records[type.arguments.front().type_id()]);
    if (type.parameter != 0 || type.effect_declaration != 0)
        return nullptr;
    const auto found = type_references_.find(type.symbol);
    return found == type_references_.end() ? nullptr : found->second;
}

TypeChecker::MemberKey TypeChecker::member_key(const HIRType &receiver, std::string_view name) const
{
    const auto normalized = resolve_alias(receiver);
    const auto *reference = type_ref(normalized);
    return { reference ? symbols_.id(reference->declaration) : 0, std::string(name) };
}

void TypeChecker::collect_methods()
{
    const auto ops = module_ids_.find("std/ops");
    if (const auto found = types_.find(
            module_symbol_key(ops == module_ids_.end() ? invalid_module : ops->second, "Eq"));
        found != types_.end())
        symbols_.instances.equality_interface
            = type_table_.intern(builtin_type(found->second.declaration, "Eq"));
    for (std::size_t file = 0; file < files_.size(); ++file) {
        for (const auto &top : files_[file].declarations) {
            const auto *function = std::get_if<FuncDecl>(&top.value);
            if (!function)
                continue;
            if (function->method_owner) {
                const auto owner = type_of(*function->method_owner);
                if (!methods_
                        .emplace(member_key(owner, function->name), FunctionRef { function, file })
                        .second)
                    report(file, "duplicate method `" + function->name + "`", function->span);
            }
        }
    }
    for (std::size_t file = 0; file < files_.size(); ++file) {
        for (const auto &syntax : files_[file].instances) {
            const auto contract = resolve_alias(type_of(syntax->contract));
            const auto target = type_table_.intern(resolve_alias(type_of(syntax->target)));
            if (contract.effect_declaration) {
                collect_effect_implementation(*syntax, file, type_table_.intern(contract), target);
                continue;
            }
            const auto *definition = declaration_for(contract);
            if (!definition || definition->kind != TypeDecl::Kind::Interface) {
                report(file, "instance requires an interface or effect", syntax->contract.span);
                continue;
            }
            InterfaceInstance instance;
            instance.interface_type = type_table_.intern(contract);
            instance.target_type = target;
            instance.file_index = file;
            instance.span = syntax->span;
            for (const auto id : symbols_.parameters.at(syntax.get()))
                instance.parameters.push_back(symbols_.generic_parameters.at(id));
            symbols_.append_bounds(instance.constraints, instance.parameters, type_table_);
            const auto requirements
                = interface_methods(type_table_.records[instance.interface_type],
                    type_table_.records[instance.target_type]);
            instance.methods.resize(requirements.size(), std::numeric_limits<FunctionId>::max());
            for (const auto &top : files_[file].members(*syntax)) {
                const auto *function = &std::get<FuncDecl>(top.value);
                if (function->is_control) {
                    report(
                        file, "interface instances cannot contain control members", function->span);
                    continue;
                }
                const auto found = std::ranges::find_if(requirements,
                    [&](const auto &method) { return method.name == function->name; });
                if (found == requirements.end()) {
                    report(file, "method `" + function->name + "` is not declared by the interface",
                        function->span);
                    continue;
                }
                auto &slot
                    = instance.methods[static_cast<std::size_t>(found - requirements.begin())];
                if (slot != std::numeric_limits<FunctionId>::max())
                    report(
                        file, "duplicate instance method `" + function->name + "`", function->span);
                slot = symbols_.functions.at(function);
            }
            symbols_.instances.entries.push_back(std::move(instance));
        }
    }
}

bool TypeChecker::receiver_needs_address(
    const HIRType &parameter, const HIRType &argument, bool location)
{
    const auto type = type_table_.records[resolved_type_id(parameter)];
    return location && type.kind == HIRType::Kind::Pointer
        && same_type(type_table_.records[type.arguments.front().type_id()], argument);
}

bool TypeChecker::can_take_address(const Expr &expression) const
{
    if (is_location(expression))
        return true;
    if (expression.kind == Expr::Kind::Call || expression.kind == Expr::Kind::StructLiteral
        || expression.kind == Expr::Kind::ArrayLiteral
        || expression.kind == Expr::Kind::TupleLiteral)
        return true;
    const auto found = facts_.resolved_expressions.find(&expression);
    return expression.kind == Expr::Kind::Bracket && !expression.children.empty()
        && found != facts_.resolved_expressions.end()
        && (found->second.tuple_index || found->second.positional_field)
        && can_take_address(*expression.children.front());
}

void TypeChecker::collect_effect_implementation(
    const InstanceSyntax &syntax, std::size_t file, TypeId effect_type, TypeId target_type)
{
    if (!syntax.generic_parameters.empty()) {
        report(file, "effect instance parameters are inferred from the target type", syntax.span);
        return;
    }
    EffectImplementation implementation;
    implementation.syntax = &syntax;
    implementation.file = file;
    implementation.effect_type = effect_type;
    implementation.target_type = target_type;
    implementation.effect
        = symbols_.effect_sources.at(type_table_.records[effect_type].effect_declaration);
    for (const auto id : symbols_.parameters.at(&syntax))
        implementation.parameters.push_back(symbols_.generic_parameters.at(id));
    for (const auto &top : files_[file].members(syntax)) {
        const auto &function = std::get<FuncDecl>(top.value);
        if (function.is_private)
            report(file, "effect members use the visibility of their instance", function.span);
        if (!implementation.members.emplace(function.name, FunctionRef { &function, file }).second)
            report(file, "duplicate effect implementation member `" + function.name + "`",
                function.span);
    }
    effect_owners_.emplace(&syntax, effect_implementations_.size());
    effect_implementations_.push_back(std::move(implementation));
}

std::optional<std::vector<GenericArgument>> TypeChecker::match_effect_implementation(
    const EffectImplementation &implementation, TypeId effect, TypeId target)
{
    TypeSolver solver(type_table_);
    solver.origins.push_back({ implementation.syntax->span });
    GenericBindings bindings;
    for (const auto &parameter : implementation.parameters) {
        if (parameter.kind == GenericParameter::Kind::Type)
            bindings.types.emplace(parameter.symbol, solver.variable());
        else
            bindings.constants.emplace(parameter.symbol, solver.constants.variable());
    }
    TypeSubstitution substitution(type_table_, bindings);
    solver.equate(substitution.apply(implementation.effect_type), effect, 0);
    solver.equate(substitution.apply(implementation.target_type), target, 0);
    const auto solution = solver.unify();
    if (!solution.errors.empty() || !type_queries(solution.constraints).empty()
        || !solution.constants.conflicts.empty() || !solution.constants.unresolved.empty())
        return std::nullopt;
    std::vector<GenericArgument> result;
    for (const auto &parameter : implementation.parameters) {
        if (parameter.kind == GenericParameter::Kind::Type) {
            const auto type = solution.resolve(bindings.types.at(parameter.symbol));
            if (TypeAnalysis(type_table_).inspect(type).inference)
                return std::nullopt;
            result.emplace_back(type);
        } else {
            result.emplace_back(solution.resolve(bindings.constants.at(parameter.symbol)));
        }
    }
    return result;
}

void TypeChecker::validate_effect_implementations()
{
    for (std::size_t i = 0; i < effect_implementations_.size(); ++i) {
        const auto &implementation = effect_implementations_[i];
        current_file_ = implementation.file;
        const auto &syntax = *implementation.syntax;
        if (implementation.effect->is_error) {
            report(current_file_,
                "error effects are handled with `catch` and cannot be implemented", syntax.span);
            continue;
        }
        const auto effect_type = type_table_.records[implementation.effect_type];
        const auto target_type = type_table_.records[implementation.target_type];
        const auto *target = declaration_for(target_type);
        validate_type(target_type, current_file_, { });
        if (target_type.kind != HIRType::Kind::Named)
            report(current_file_, "effect implementation target must resolve to a named type",
                syntax.target.span);
        check_generic_arguments(symbols_.parameters.at(implementation.effect),
            effect_type.arguments, syntax.contract.span);
        std::size_t effect_file = current_file_;
        for (const auto &[name, reference] : effects_)
            if (reference.declaration == implementation.effect)
                effect_file = reference.file_index;
        if (module_key(effect_file) != module_key(current_file_)
            && (!target || core_primitive(*target)
                || module_key(type_decl_file(*target)) != module_key(current_file_)))
            report(current_file_,
                "effect implementation must be declared in the effect or target type definition "
                "module",
                syntax.span);
        const bool has_private_operation
            = std::ranges::any_of(implementation.effect->operations, &InterfaceMethod::is_private);
        if (has_private_operation
            && (!target || core_primitive(*target)
                || module_key(type_decl_file(*target)) != module_key(effect_file)))
            report(current_file_,
                "private effect operations can only be implemented for types in the effect "
                "definition module",
                syntax.span);
        if (implementation.effect->is_private
            && module_key(effect_file) != module_key(current_file_))
            report(current_file_, "private effect cannot be implemented from another module",
                syntax.span);
        for (std::size_t j = 0; j < i; ++j) {
            const auto &other = effect_implementations_[j];
            TypeSolver solver(type_table_);
            solver.origins.push_back({ syntax.span, other.syntax->span });
            const auto instantiate = [&](const EffectImplementation &entry) {
                GenericBindings bindings;
                for (const auto &parameter : entry.parameters) {
                    if (parameter.kind == GenericParameter::Kind::Type)
                        bindings.types.emplace(parameter.symbol, solver.variable());
                    else
                        bindings.constants.emplace(parameter.symbol, solver.constants.variable());
                }
                return TypeSubstitution(type_table_, std::move(bindings));
            };
            auto left = instantiate(implementation);
            auto right = instantiate(other);
            solver.equate(
                left.apply(implementation.effect_type), right.apply(other.effect_type), 0);
            solver.equate(
                left.apply(implementation.target_type), right.apply(other.target_type), 0);
            const auto solution = solver.unify();
            if (solution.errors.empty() && solution.constants.conflicts.empty())
                report(current_file_, "overlapping effect implementations", syntax.span);
        }
        TypeSubstitution effect_substitution(
            type_table_, symbols_.parameters.at(implementation.effect), effect_type.arguments);
        for (const auto &[name, reference] : implementation.members)
            if (std::ranges::none_of(implementation.effect->operations,
                    [&](const auto &operation) { return operation.name == name; }))
                report(current_file_, "effect has no operation `" + name + "`",
                    reference.declaration->span);
        for (const auto &operation : implementation.effect->operations) {
            const auto found = implementation.members.find(operation.name);
            if (found == implementation.members.end()) {
                report(current_file_,
                    "effect implementation is missing operation `" + operation.name + "`",
                    syntax.span);
                continue;
            }
            const auto &function = *found->second.declaration;
            GenericBindings alpha;
            const auto &function_ids = symbols_.parameters.at(&function);
            const auto offset = function_parameter_offset(function);
            const auto &operation_ids = symbols_.parameters.at(&operation);
            bool valid = function.parameters.size() == operation.parameters.size() + 1
                && function_ids.size() - offset == operation_ids.size();
            for (std::size_t p = 0; valid && p < operation_ids.size(); ++p) {
                const auto &actual = symbols_.generic_parameters.at(function_ids[offset + p]);
                const auto &required = symbols_.generic_parameters.at(operation_ids[p]);
                valid = actual.kind == required.kind;
                if (actual.kind == GenericParameter::Kind::Type) {
                    HIRType parameter;
                    parameter.parameter = required.symbol;
                    alpha.types.emplace(actual.symbol, type_table_.intern(parameter));
                } else {
                    auto parameter = ConstantExpression::parameter_value(required.symbol);
                    if (required.kind == GenericParameter::Kind::String)
                        parameter.string_type = true;
                    else if (required.kind == GenericParameter::Kind::Integer
                        && required.constant_type)
                        parameter.integer_type
                            = constant_integer_type(type_table_.records[*required.constant_type]);
                    alpha.constants.emplace(actual.symbol, std::move(parameter));
                }
            }
            TypeSubstitution rename(type_table_, std::move(alpha));
            for (std::size_t p = 0; valid && p < operation_ids.size(); ++p) {
                const auto &actual = symbols_.generic_parameters.at(function_ids[offset + p]);
                const auto &required = symbols_.generic_parameters.at(operation_ids[p]);
                if (actual.constant_type) {
                    valid = required.constant_type
                        && type_table_.equivalent(rename.apply(*actual.constant_type),
                            effect_substitution.apply(*required.constant_type));
                } else if (!bounds(actual.symbol).entries().empty()) {
                    HIRType subject;
                    subject.parameter = required.symbol;
                    std::vector<TypeId> contract;
                    for (auto b : bounds(required.symbol).interfaces())
                        contract.push_back(effect_substitution.apply(b.interface));
                    const auto implied = interface_bounds(subject, contract);
                    valid = std::ranges::all_of(
                        bounds(actual.symbol).interfaces(), [&](Implements b) {
                            const auto term = rename.apply(b.interface);
                            return std::ranges::any_of(implied, [&](TypeId candidate) {
                                return type_table_.equivalent(term, candidate);
                            });
                        });
                }
            }
            if (valid)
                valid = !function.parameters.front().variadic
                    && (same_type(type_of(function.parameters.front().type), target_type)
                        || receiver_needs_address(
                            type_of(function.parameters.front().type), target_type, true));
            for (std::size_t p = 0; valid && p < operation.parameters.size(); ++p)
                valid = function.parameters[p + 1].variadic == operation.parameters[p].variadic
                    && same_type(rename.apply(type_of(function.parameters[p + 1].type)),
                        effect_substitution.apply(type_of(operation.parameters[p].type)));
            if (valid && !function.is_control)
                valid = equivalent_type(rename.apply(function_result_type(function)),
                    effect_substitution.apply(operation_result_type(operation)));
            if (!valid)
                report(current_file_,
                    "effect implementation member `" + function.name
                        + "` has an incompatible signature",
                    function.span);
        }
    }
}

TypeChecker::FunctionAttributes TypeChecker::check_function_attributes(
    const FuncDecl &function, std::size_t file)
{
    FunctionAttributes result;
    for (const auto &attribute : function.attributes) {
        const auto &name = attribute.name;
        if (name != "inline" && name != "test") {
            report(file, "unknown function attribute `@" + name + "`", attribute.span);
            continue;
        }
        if (function.external_symbol || function.export_symbol || function.is_control) {
            report(file, "`@" + name + "` requires a Ryo function or method definition",
                attribute.span);
            continue;
        }
        if (name == "test") {
            if (result.test_only)
                report(file, "duplicate `@test` attribute", attribute.span);
            else if (attribute.argument)
                report(file, "`@test` takes no arguments", attribute.span);
            else
                result.test_only = true;
        } else if (result.inline_policy != InlinePolicy::Default)
            report(file, "duplicate `@inline` attribute", attribute.span);
        else if (!attribute.argument)
            result.inline_policy = InlinePolicy::Hint;
        else if (*attribute.argument == "always")
            result.inline_policy = InlinePolicy::Always;
        else if (*attribute.argument == "never")
            result.inline_policy = InlinePolicy::Never;
        else
            report(file, "expected `always` or `never` in `@inline`", attribute.span);
    }
    return result;
}

void TypeChecker::collect_declarations()
{
    // Validate attributes and remove test-only declarations before building the
    // ordinary symbol table. Parser retains the raw attribute syntax only.
    for (std::size_t index = 0; index < files_.size(); ++index) {
        auto &file = files_[index];
        std::vector<TopDecl> declarations;
        declarations.reserve(file.declarations.size());
        std::vector<std::pair<std::size_t, InlinePolicy>> policies;
        std::vector<std::size_t> removed;
        const auto check_signatures = [&](const std::vector<InterfaceMethod> &members) {
            for (const auto &member : members)
                for (const auto &attribute : member.attributes)
                    report(index, "function attributes require a definition", attribute.span);
        };
        for (std::size_t old_index = 0; old_index < file.declarations.size(); ++old_index) {
            auto &top = file.declarations[old_index];
            if (const auto *type = std::get_if<TypeDecl>(&top.value))
                check_signatures(type->interface_methods);
            if (const auto *effect = std::get_if<EffectDecl>(&top.value))
                check_signatures(effect->operations);
            const auto *function = std::get_if<FuncDecl>(&top.value);
            if (!function || function->attributes.empty()) {
                declarations.push_back(std::move(top));
                continue;
            }
            const auto attributes = check_function_attributes(*function, index);
            if (attributes.test_only && !test_mode_) {
                excluded_functions_.push_back({ local_symbol_key(function->name, index),
                    function->method_owner   ? function->method_owner->name
                        : function->instance ? function->instance->target.name
                                             : std::string { },
                    function->is_private });
                removed.push_back(old_index);
                continue;
            }
            declarations.push_back(std::move(top));
            if (attributes.inline_policy != InlinePolicy::Default)
                policies.emplace_back(declarations.size() - 1, attributes.inline_policy);
        }
        if (!removed.empty()) {
            file.declarations = std::move(declarations);
            for (auto &instance : file.instances) {
                const auto old_first = instance->first_member;
                const auto old_end = old_first + instance->member_count;
                const auto first_removed = static_cast<std::size_t>(
                    std::ranges::lower_bound(removed, old_first) - removed.begin());
                const auto end_removed = static_cast<std::size_t>(
                    std::ranges::lower_bound(removed, old_end) - removed.begin());
                if (!first_removed && !end_removed)
                    continue;
                auto rebased = std::make_shared<InstanceSyntax>(*instance);
                rebased->first_member -= first_removed;
                rebased->member_count -= end_removed - first_removed;
                for (std::size_t member = 0; member < rebased->member_count; ++member)
                    std::get<FuncDecl>(file.declarations[rebased->first_member + member].value)
                        .instance = rebased;
                instance = std::move(rebased);
            }
        } else {
            file.declarations = std::move(declarations);
        }
        const auto count = file.declarations.size();
        for (std::size_t i = 0; i < count; ++i) {
            auto *function = std::get_if<FuncDecl>(&file.declarations[i].value);
            if (!function)
                continue;
            if (function->role == FunctionRole::TestBody) {
                append_entry(file, i, std::exchange(function->test_origin, std::nullopt));
            } else if (!test_mode_ && file.is_root_module && function->name == "main"
                && !function->owner_target()) {
                append_entry(file, i, std::nullopt);
                main_function_ = &std::get<FuncDecl>(file.declarations[i].value);
                break;
            }
        }
        for (const auto &[position, policy] : policies)
            symbols_.inline_policies.emplace(
                &std::get<FuncDecl>(file.declarations[position].value), policy);
    }
    index_declarations();
}

void TypeChecker::index_declarations()
{
    for (std::size_t file_index = 0; file_index < files_.size(); ++file_index) {
        for (const auto &top : files_[file_index].declarations) {
            if (const auto *binding = std::get_if<VarDecl>(&top.value)) {
                const auto key = local_symbol_key(binding->name, file_index);
                if (user_type_names_.contains(key) || user_function_names_.contains(key)
                    || user_effect_names_.contains(key) || constant_bindings_.contains(key)
                    || globals_.contains(key))
                    report(file_index, "duplicate top-level declaration `" + binding->name + "`",
                        binding->span);
                else if (binding->kind == VarDecl::Kind::Const)
                    constant_bindings_.emplace(key, VarRef { binding, file_index });
                else
                    globals_.emplace(key, VarRef { binding, file_index });
                continue;
            }
            if (const auto *type = std::get_if<TypeDecl>(&top.value)) {
                symbols_.add(type);
                const auto key = local_symbol_key(type->name, file_index);
                if (user_type_names_.contains(key) || user_function_names_.contains(key)
                    || user_effect_names_.contains(key) || constant_bindings_.contains(key)
                    || globals_.contains(key)) {
                    report(file_index, "duplicate top-level declaration `" + type->name + "`");
                } else {
                    const auto entry = types_.emplace(key, TypeRef { type, file_index }).first;
                    type_references_.emplace(symbols_.id(type), &entry->second);
                    user_type_names_.insert(key);
                }
                continue;
            }

            if (const auto *effect = std::get_if<EffectDecl>(&top.value)) {
                symbols_.add(effect);
                const auto key = local_symbol_key(effect->name, file_index);
                if (user_type_names_.contains(key) || user_function_names_.contains(key)
                    || user_effect_names_.contains(key) || constant_bindings_.contains(key)
                    || globals_.contains(key)) {
                    report(file_index, "duplicate top-level declaration `" + effect->name + "`",
                        effect->span);
                } else {
                    const auto entry
                        = effects_.emplace(key, EffectRef { effect, file_index }).first;
                    effect_references_.emplace(symbols_.id(effect), &entry->second);
                    user_effect_names_.insert(key);
                }
                continue;
            }

            const auto *function = std::get_if<FuncDecl>(&top.value);
            if (function == nullptr)
                continue;
            if (condition_bindings_ && !test_mode_
                && std::ranges::any_of(function->attributes,
                    [](const auto &attribute) { return attribute.name == "test"; }))
                continue;
            const auto id = static_cast<FunctionId>(symbols_.functions.size());
            symbols_.functions.emplace(function, id);
            function_sources_.emplace(id, FunctionRef { function, file_index });
            if (function->role == FunctionRole::Ordinary && !function->owner_target()) {
                const auto key = local_symbol_key(function->name, file_index);
                if (user_function_names_.contains(key) || user_type_names_.contains(key)
                    || user_effect_names_.contains(key) || constant_bindings_.contains(key)
                    || globals_.contains(key)) {
                    report(file_index, "duplicate top-level declaration `" + function->name + "`",
                        function->span);
                } else {
                    functions_.emplace(key, FunctionRef { function, file_index });
                    user_function_names_.insert(key);
                }
            }
        }
    }
    if (!globals_.empty()) {
        global_initializer_.name = "__global_init";
        global_initializer_.uses.emplace();
        const auto id = static_cast<FunctionId>(symbols_.functions.size());
        symbols_.functions.emplace(&global_initializer_, id);
        symbols_.parameters.emplace(&global_initializer_, std::vector<SymbolId> { });
        symbols_.scopes.emplace(
            &global_initializer_, std::unordered_map<std::string, SymbolId> { });
        facts_.global_initializer = id;
    }
}

void TypeChecker::validate_imports()
{
    using ImportIdentity
        = std::variant<std::monostate, ModuleId, const TypeDecl *, const EffectDecl *,
            const FuncDecl *, const VarDecl *, const VariantDecl *, const InterfaceMethod *>;
    imported_symbols_.assign(files_.size(), { });
    module_aliases_.assign(files_.size(), { });
    for (std::size_t file = 0; file < files_.size(); ++file) {
        std::unordered_map<std::string, ImportIdentity> bindings;
        for (const auto &import : files_[file].imports) {
            const auto owner = import_modules_.at(&import);
            const auto module_name
                = [&](std::string_view name) { return module_symbol_key(owner, name); };
            if (import.kind == ImportDecl::Kind::Module) {
                const auto path = import.path;
                const auto default_alias = path.substr(
                    path.find_last_of('/') == std::string::npos ? 0 : path.find_last_of('/') + 1);
                const auto alias = import.module_alias.value_or(default_alias);
                const ImportIdentity identity = owner;
                if (const auto found = bindings.find(alias);
                    found != bindings.end() && found->second != identity) {
                    report(file, "conflicting import binding `" + alias + "`", import.span);
                } else {
                    bindings.emplace(alias, identity);
                    module_aliases_[file].insert_or_assign(alias, owner);
                }
                continue;
            }
            for (const auto &item : import.items) {
                if (item.path.empty()) {
                    report(file, "imported symbol path is empty", item.span);
                    continue;
                }
                const auto local = item.alias.value_or(item.path.back());
                const auto source_name = [&] {
                    std::string result = item.path.front();
                    for (std::size_t index = 1; index < item.path.size(); ++index)
                        result += "." + item.path[index];
                    return result;
                }();
                const auto key = module_name(item.path.front());
                ImportIdentity identity;
                bool is_private = false;
                std::optional<ImportedSymbol> target;
                if (item.path.size() == 1) {
                    std::visit(
                        [&](const auto &member) {
                            if constexpr (!std::is_same_v<std::decay_t<decltype(member)>,
                                              std::nullptr_t>) {
                                identity = member->declaration;
                                is_private = member->declaration->is_private;
                                target = ImportedSymbol { key, *member };
                            }
                        },
                        lookup_symbol(key));
                } else if (item.path.size() == 2) {
                    const auto found = types_.find(key);
                    if (found != types_.end()) {
                        const auto *enum_type
                            = find_enum(builtin_type(found->second.declaration, item.path.front()));
                        const auto member = enum_type == nullptr
                            ? std::vector<VariantDecl>::const_iterator { }
                            : std::ranges::find(
                                  enum_type->variants, item.path[1], &VariantDecl::name);
                        if (enum_type != nullptr && member != enum_type->variants.end()) {
                            identity = &*member;
                            is_private = found->second.declaration->is_private;
                            target
                                = ImportedSymbol { { }, ImportedVariant { enum_type, &*member } };
                        }
                    }
                    if (std::holds_alternative<std::monostate>(identity)) {
                        const auto effect = effects_.find(key);
                        if (effect != effects_.end()) {
                            const auto &declaration = *effect->second.declaration;
                            const auto operation = std::ranges::find(
                                declaration.operations, item.path[1], &InterfaceMethod::name);
                            if (operation != declaration.operations.end()) {
                                identity = &*operation;
                                is_private = declaration.is_private || operation->is_private;
                                target = ImportedSymbol { { },
                                    ImportedEffectOperation { effect->second, &*operation } };
                            }
                        }
                    }
                }
                if (std::holds_alternative<std::monostate>(identity)) {
                    if (item.path.size() == 1 && diagnose_test_only(key, file, item.span))
                        continue;
                    report(file, "unknown imported symbol `" + source_name + "`", item.span);
                    continue;
                }
                if (is_private && owner != module_key(file))
                    report(file, "private symbol cannot be imported", item.span);
                const auto local_key = local_symbol_key(local, file);
                if (types_.contains(local_key) || effects_.contains(local_key)
                    || functions_.contains(local_key) || globals_.contains(local_key)
                    || constant_bindings_.contains(local_key))
                    report(file,
                        "imported name conflicts with a top-level declaration `" + local + "`",
                        item.span);
                if (const auto found = bindings.find(local);
                    found != bindings.end() && found->second != identity)
                    report(file, "conflicting import binding `" + local + "`", item.span);
                else {
                    bindings.emplace(local, identity);
                    imported_symbols_[file].insert_or_assign(local, *target);
                }
            }
        }
    }
}

void TypeChecker::validate_declarations()
{
    std::unordered_map<std::string, FunctionRef> native_symbols;
    const auto compatible = [&](TypeId left, TypeId right, auto &seen, const auto &self) -> bool {
        left = type_table_.resolve_alias(left);
        right = type_table_.resolve_alias(right);
        if (left == right || !seen.emplace(left, right).second)
            return true;
        const auto &a = type_table_.records[left];
        const auto &b = type_table_.records[right];
        if (a.kind != b.kind || a.c_variadic != b.c_variadic)
            return false;
        if (a.layout || b.layout)
            return a.layout && b.layout && a.layout->scalar_bits == b.layout->scalar_bits
                && a.layout->scalar_signed == b.layout->scalar_signed
                && a.layout->scalar_boolean == b.layout->scalar_boolean
                && a.layout->scalar_floating == b.layout->scalar_floating
                && a.layout->pointer_sized == b.layout->pointer_sized;
        if (a.kind == HIRType::Kind::Void || b.kind == HIRType::Kind::Void
            || (a.kind == HIRType::Kind::Named && a.declaration_kind == TypeDecl::Kind::Unknown)
            || (b.kind == HIRType::Kind::Named && b.declaration_kind == TypeDecl::Kind::Unknown))
            return false;
        if (a.fields.size() != b.fields.size() || a.arguments.size() != b.arguments.size()
            || a.array_length != b.array_length || a.c_layout != b.c_layout)
            return false;
        for (std::size_t index = 0; index < a.arguments.size(); ++index)
            if (!self(a.arguments[index].type_id(), b.arguments[index].type_id(), seen, self))
                return false;
        for (std::size_t index = 0; index < a.fields.size(); ++index)
            if (!self(a.fields[index].type, b.fields[index].type, seen, self))
                return false;
        return true;
    };
    for (std::size_t file_index = 0; file_index < files_.size(); ++file_index) {
        current_file_ = file_index;
        selector_resolutions_.clear();
        for (const auto &top : files_[file_index].declarations) {
            if (const auto *type = std::get_if<TypeDecl>(&top.value)) {
                validate_type_decl(*type, file_index);
            } else if (const auto *function = std::get_if<FuncDecl>(&top.value)) {
                validate_func_decl(*function, file_index);
                const auto symbol
                    = function->export_symbol ? function->export_symbol : function->external_symbol;
                if (symbol) {
                    const auto [found, inserted]
                        = native_symbols.try_emplace(*symbol, FunctionRef { function, file_index });
                    if (!inserted) {
                        std::set<std::pair<TypeId, TypeId>> seen;
                        const auto *previous = found->second.declaration;
                        if ((function->export_symbol && previous->export_symbol)
                            || !compatible(type_table_.intern(c_function_type(*function)),
                                type_table_.intern(c_function_type(*previous)), seen, compatible))
                            report(file_index,
                                "incompatible declarations of external symbol `" + *symbol + "`",
                                function->span);
                        if (function->export_symbol)
                            found->second = { function, file_index };
                    }
                }
            } else if (const auto *effect = std::get_if<EffectDecl>(&top.value)) {
                validate_effect_decl(*effect, file_index);
            }
        }
    }
}

void TypeChecker::validate_effect_decl(const EffectDecl &effect, std::size_t file_index)
{
    for (const auto &constraint : effect.parameter_constraints)
        if (constraint) {
            validate_constraint(*constraint, file_index, effect.parameters);
            validate_interface_constraint(*constraint, file_index);
        }
    std::unordered_set<std::string> parameters(effect.parameters.begin(), effect.parameters.end());
    if (parameters.size() != effect.parameters.size())
        report(file_index, "duplicate effect type parameter", effect.span);
    std::unordered_set<std::string> operations;
    for (const auto &operation : effect.operations) {
        if (!operations.insert(operation.name).second)
            report(
                file_index, "duplicate effect operation `" + operation.name + "`", operation.span);
        if (operation.is_suspending
            && (effect.is_error
                || (operation.return_type.has_value()
                    && operation.return_type->kind == TypeExpr::Kind::Never)))
            report(file_index,
                "a `suspend` operation cannot be an error operation or have result type `Never`",
                operation.span);
        auto signature_parameters = effect.parameters;
        signature_parameters.insert(signature_parameters.end(),
            operation.generic_parameters.begin(), operation.generic_parameters.end());
        for (const auto &constraint : operation.parameter_constraints)
            if (constraint) {
                validate_constraint(*constraint, file_index, signature_parameters);
                validate_interface_constraint(*constraint, file_index);
            }
        std::unordered_set<std::string> names;
        for (const auto &parameter : operation.parameters) {
            if (!names.insert(parameter.name).second)
                report(file_index, "duplicate effect operation parameter `" + parameter.name + "`",
                    parameter.span);
            validate_type(type_of(parameter.type), file_index, signature_parameters);
        }
        if (operation.return_type.has_value()
            && operation.return_type->kind != TypeExpr::Kind::Never)
            validate_type(type_of(*operation.return_type), file_index, signature_parameters);
    }
}

void TypeChecker::validate_effect_bound(const std::optional<std::vector<TypeExpr>> &effects,
    std::size_t file_index, const std::vector<std::string> &parameters)
{
    if (!effects)
        return;
    std::unordered_set<TypeId> listed;
    for (const auto &syntax : *effects) {
        const auto effect = type_of(syntax);
        const auto found = effect_references_.find(effect.effect_declaration);
        if (effect.kind != HIRType::Kind::Named || found == effect_references_.end()) {
            report(file_index, "unknown effect `" + effect.name + "`", effect.span);
            continue;
        }
        if (found->second->declaration->is_private
            && module_key(found->second->file_index) != module_key(file_index))
            report(
                file_index, "private effect cannot be referenced from another module", effect.span);
        if (found->second->declaration->parameters.size() != effect.arguments.size())
            report(file_index, "wrong number of effect type arguments", effect.span);
        validate_pack_use(effect, file_index, syntax.span);
        check_generic_arguments(
            symbols_.parameters.at(found->second->declaration), effect.arguments, effect.span);
        if (!listed.insert(type_table_.intern(effect)).second)
            report(file_index, "duplicate effect in effect row", effect.span);
        for (const auto &argument : effect.arguments)
            if (argument.is_type())
                validate_type(type_table_.records[argument.type_id()], file_index, parameters);
    }
}

void TypeChecker::validate_type_cycles()
{
    std::unordered_map<SymbolId, int> colors;
    std::unordered_set<SymbolId> reported;
    for (const auto &[id, reference] : type_references_)
        visit_type_declaration(id, colors, reported);

    std::unordered_map<SymbolId, int> embedding_colors;
    const auto visit_embedding = [&](const TypeDecl &declaration, const auto &self) -> void {
        auto &color = embedding_colors[symbols_.id(&declaration)];
        if (color == 2)
            return;
        if (color == 1) {
            report(type_decl_file(declaration), "interface embedding cycle", declaration.span);
            return;
        }
        color = 1;
        for (const auto &syntax : declaration.embedded_interfaces) {
            const auto *target = declaration_for(resolve_alias(type_of(syntax)));
            if (target && target->kind == TypeDecl::Kind::Interface)
                self(*target, self);
        }
        color = 2;
    };
    for (const auto &[name, reference] : types_)
        if (reference.declaration->kind == TypeDecl::Kind::Interface)
            visit_embedding(*reference.declaration, visit_embedding);
    if (!diagnostics_.empty())
        return;

    std::unordered_map<SymbolId, std::vector<SymbolId>> graph;
    for (const auto &[name, reference] : type_references_) {
        const auto &declaration = *reference->declaration;
        if (declaration.kind != TypeDecl::Kind::Interface)
            continue;
        auto &edges = graph[name];
        const auto add_references = [&](const HIRType &type, const auto &self) -> void {
            if (type.kind == HIRType::Kind::Named) {
                const auto target = type_references_.find(type.symbol);
                if (target != type_references_.end()
                    && target->second->declaration->kind == TypeDecl::Kind::Interface) {
                    edges.push_back(target->first);
                }
            }
            for (const auto &argument : type.arguments)
                if (argument.is_type())
                    self(type_table_.records[argument.type_id()], self);
        };
        for (const auto &constraint : declaration.parameter_constraints) {
            if (constraint.has_value())
                for (const auto &term : constraint->terms)
                    add_references(type_of(term), add_references);
        }
        for (const auto &embedded : declaration.embedded_interfaces) {
            add_references(type_of(embedded), add_references);
        }
    }

    std::unordered_map<SymbolId, std::size_t> index;
    std::unordered_map<SymbolId, std::size_t> lowlink;
    std::unordered_set<SymbolId> on_stack;
    std::vector<SymbolId> stack;
    std::size_t next_index = 0;
    const auto visit = [&](SymbolId name, const auto &self) -> void {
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

        std::vector<SymbolId> component;
        while (!stack.empty()) {
            auto member = stack.back();
            stack.pop_back();
            on_stack.erase(member);
            component.push_back(member);
            if (member == name)
                break;
        }
        std::unordered_set<SymbolId> members(component.begin(), component.end());
        bool cyclic = component.size() > 1;
        bool has_requirement = false;
        bool has_external_constraint = false;
        for (const auto &member : component) {
            const auto &declaration = *type_references_.at(member)->declaration;
            has_requirement = has_requirement || !declaration.interface_methods.empty();
            for (const auto &target : graph[member]) {
                cyclic = cyclic || target == member;
                has_external_constraint = has_external_constraint || !members.contains(target);
            }
        }
        if (cyclic && !has_requirement && !has_external_constraint) {
            const auto found = type_references_.find(component.front());
            const auto &declaration = *found->second->declaration;
            report(found->second->file_index,
                "interface constraint cycle has no method requirements", declaration.span);
        }
    };
    for (const auto &[name, edges] : graph) {
        static_cast<void>(edges);
        if (!index.contains(name))
            visit(name, visit);
    }
}

void TypeChecker::visit_type_declaration(SymbolId name, std::unordered_map<SymbolId, int> &colors,
    std::unordered_set<SymbolId> &reported)
{
    auto &color = colors[name];
    if (color == 1) {
        if (reported.insert(name).second) {
            const auto found = type_references_.find(name);
            report(found->second->file_index,
                "recursive type definition involving `" + found->second->declaration->name + "`");
        }
        return;
    }
    if (color == 2) {
        return;
    }
    color = 1;
    const auto found = type_references_.find(name);
    if (found != type_references_.end()) {
        const auto &declaration = *found->second->declaration;
        const auto visit = [&](const HIRType &type, const auto &self) -> void {
            if (type.kind == HIRType::Kind::Pointer || type.kind == HIRType::Kind::Slice
                || type.kind == HIRType::Kind::CFunction) {
                return;
            }
            if (type.kind == HIRType::Kind::Named) {
                const auto target = type_references_.find(type.symbol);
                if (target != type_references_.end()) {
                    visit_type_declaration(target->first, colors, reported);
                }
            }
            for (const auto &argument : type.arguments) {
                if (argument.is_type())
                    self(type_table_.records[argument.type_id()], self);
            }
        };
        if (declaration.underlying.has_value()) {
            for (const auto &term : declaration.underlying->terms)
                visit(type_of(term), visit);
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
    std::unordered_map<std::string, SymbolId> type_parameters;
    if (const auto found = symbols_.parameters.find(&type); found != symbols_.parameters.end())
        for (std::size_t index = 0; index < type.parameters.size(); ++index)
            type_parameters.emplace(type.parameters[index], found->second[index]);
    if (type.alignment)
        declaration_alignments_[&type]
            = alignment_value(type.alignment, file_index, type_parameters, type.span);
    else
        declaration_alignments_[&type] = std::nullopt;
    facts_.declaration_alignments[&type] = declaration_alignments_[&type];
    if (type.alignment)
        facts_.declaration_alignment_expressions[&type] = alignment_expression(
            resolve_constant_syntax(*type.alignment, file_index, type_parameters));
    if (type.kind == TypeDecl::Kind::Unknown && !type.parameters.empty())
        report(file_index, "unknown types cannot declare type parameters", type.span);
    if (type.c_layout) {
        if (!type.parameters.empty() || type.fields.empty())
            report(file_index, "C records require fields and cannot declare type parameters",
                type.span);
        for (const auto &field : type.fields)
            if (!c_compatible(facts_.checked_type_expressions.at(&field.type), true))
                report(file_index, "field is not a supported C layout type", field.span);
    }
    std::unordered_set<std::string> names;
    std::unordered_set<std::string> parameters(type.parameters.begin(), type.parameters.end());
    if (parameters.size() != type.parameters.size()) {
        report(file_index, "duplicate type parameter");
    }
    if (type.parameter_constraints.size() != type.parameters.size())
        report(file_index, "type parameter constraints do not match type parameters", type.span);
    if (type.kind == TypeDecl::Kind::Struct || type.kind == TypeDecl::Kind::NewType) {
        for (const auto &field : type.fields) {
            if (field.alignment)
                field_alignments_[&field]
                    = alignment_value(field.alignment, file_index, type_parameters, field.span);
            else
                field_alignments_[&field] = std::nullopt;
            facts_.field_alignments[&field] = field_alignments_[&field];
            if (field.alignment)
                facts_.field_alignment_expressions[&field] = alignment_expression(
                    resolve_constant_syntax(*field.alignment, file_index, type_parameters));
            if (!names.insert(field.name).second) {
                report(file_index, "duplicate structure field `" + field.name + "`");
            }
            const auto field_type = type_of(field.type);
            if (type.kind == TypeDecl::Kind::NewType) {
                if (resolve_alias(field_type).kind == HIRType::Kind::Void) {
                    report(file_index, "void cannot be the type of a positional field", field.span);
                    continue;
                }
                if (type.fields.size() == 1
                    && type_table_.incomplete(type_table_.intern(field_type)))
                    continue;
            }
            validate_type(field_type, file_index, type.parameters);
        }
    }
    if (type.kind == TypeDecl::Kind::Enum) {
        if (type.underlying.has_value()) {
            if (!type.parameters.empty())
                report(
                    file_index, "integer-backed enums cannot declare type parameters", type.span);
            if (type.underlying->terms.size() != 1) {
                report(file_index,
                    "integer-backed enum underlying type must be a single integer type",
                    type.underlying->span);
            } else {
                const auto underlying = type_of(type.underlying->terms.front());
                const auto *declaration = declaration_for(underlying);
                const auto *primitive
                    = declaration == nullptr ? nullptr : core_primitive(*declaration);
                if (declaration != nullptr && declaration->kind == TypeDecl::Kind::Alias)
                    report(file_index, "integer-backed enum underlying type cannot be a type alias",
                        type.underlying->terms.front().span);
                else if (primitive == nullptr || !primitive->layout.scalar_signed
                    || primitive->boolean)
                    report(file_index,
                        "integer-backed enum underlying type must be a built-in integer type",
                        type.underlying->terms.front().span);
            }
        }
        std::optional<HIRType> underlying;
        if (type.underlying && type.underlying->terms.size() == 1)
            underlying = type_of(type.underlying->terms.front());
        std::optional<BigInt> next_value { BigInt(0) };
        std::unordered_set<std::string> values;
        for (const auto &variant : type.variants) {
            if (!names.insert(variant.name).second) {
                report(file_index, "duplicate enum variant `" + variant.name + "`");
            }
            if (variant.payload.has_value()) {
                validate_type(type_of(*variant.payload), file_index, type.parameters);
                if (underlying)
                    report(file_index, "integer-backed enums cannot have payload variants",
                        variant.span);
            }
            if (!underlying) {
                if (variant.value)
                    report(file_index, "enum variant values require an integer-backed enum",
                        variant.value->span);
                continue;
            }
            auto value = variant.value
                ? resolve_constant_syntax(*variant.value, file_index, current_parameters())
                : std::optional { ConstantExpression::integer_value(*next_value) };
            if (!value)
                continue;
            if (!constant_matches_type(*value, *underlying)) {
                report_type_mismatch(file_index, "enum variant value", *underlying,
                    constant_type(*value), variant.value ? variant.value->span : variant.span);
                continue;
            }
            value = convert_constant_value(
                std::move(*value), *underlying, variant.value ? variant.value->span : variant.span);
            if (!value)
                continue;
            const auto integer = concrete_integer(*value);
            if (!integer)
                continue;
            if (!values.insert(integer->decimal()).second) {
                report(
                    file_index, "integer-backed enum variant values must be unique", variant.span);
                continue;
            }
            facts_.enum_variant_values.insert_or_assign(&variant, std::move(*value));
            next_value = *integer + BigInt(1);
        }
    }
    if (type.underlying && type.underlying->terms.size() > 1)
        validate_constraint(*type.underlying, file_index, type.parameters);
    else if (type.underlying) {
        const auto underlying = type_of(*type.underlying);
        if (!type_table_.incomplete(type_table_.intern(underlying)))
            validate_type(
                underlying, file_index, type.parameters, type.kind == TypeDecl::Kind::Alias);
    }
    for (const auto &constraint : type.parameter_constraints) {
        if (constraint.has_value()) {
            validate_constraint(*constraint, file_index, type.parameters);
            validate_interface_constraint(*constraint, file_index);
        }
    }
    if (type.kind == TypeDecl::Kind::Interface) {
        std::unordered_set<std::string> methods;
        auto interface_parameters = type.parameters;
        interface_parameters.emplace_back(self_type_name);
        for (const auto &method : type.interface_methods) {
            if (!methods.insert(method.name).second)
                report(file_index, "duplicate interface method `" + method.name + "`", method.span);
            std::unordered_set<std::string> method_parameters;
            auto signature_parameters = interface_parameters;
            if (method.parameter_constraints.size() != method.generic_parameters.size())
                report(file_index,
                    "interface method parameter constraints do not match its generic parameters",
                    method.span);
            for (std::size_t index = 0; index < method.generic_parameters.size(); ++index) {
                const auto &name = method.generic_parameters[index];
                if (!method_parameters.insert(name).second)
                    report(file_index, "duplicate interface method type parameter `" + name + "`",
                        index < method.parameter_spans.size() ? method.parameter_spans[index]
                                                              : method.span);
                signature_parameters.push_back(name);
                if (index < method.parameter_constraints.size()
                    && method.parameter_constraints[index]) {
                    validate_constraint(
                        *method.parameter_constraints[index], file_index, signature_parameters);
                    validate_interface_constraint(*method.parameter_constraints[index], file_index);
                }
            }
            for (const auto &parameter : method.parameters)
                validate_type(type_of(parameter.type), file_index, signature_parameters);
            if (method.return_type.has_value() && method.return_type->kind != TypeExpr::Kind::Never)
                validate_type(type_of(*method.return_type), file_index, signature_parameters);
            validate_effect_bound(method.uses, file_index, signature_parameters);
        }
        for (const auto &embedded : type.embedded_interfaces) {
            validate_type(type_of(embedded), file_index, type.parameters, true);
            const auto *definition = declaration_for(resolve_alias(type_of(embedded)));
            if (!definition || definition->kind != TypeDecl::Kind::Interface)
                report(file_index, "interface embedding requires an interface", embedded.span);
        }
    }
}

HIRType TypeChecker::c_function_type(const FuncDecl &function)
{
    HIRType result;
    result.kind = HIRType::Kind::CFunction;
    result.c_variadic = function.c_variadic;
    result.arguments.emplace_back(type_table_.intern(function_result_type(function)));
    for (const auto &parameter : function.parameters)
        result.arguments.emplace_back(type_table_.intern(type_of(parameter.type)));
    return result;
}

std::optional<HIRType> TypeChecker::function_type(const FuncDecl &function)
{
    if (current_function_ != nullptr)
        effect_dependencies_[current_function_].push_back(&function);
    if (function.is_control
        || (function.instance && effect_owners_.contains(function.instance.get()))
        || !function.generic_parameters.empty() || function.c_variadic
        || (!function.parameters.empty() && function.parameters.back().variadic))
        return std::nullopt;
    HIRType result;
    result.kind = HIRType::Kind::Function;
    result.arguments.emplace_back(type_table_.intern(function_result_type(function)));
    for (const auto &parameter : function.parameters)
        result.arguments.emplace_back(type_table_.intern(type_of(parameter.type)));
    static const EffectRequirements empty_effects;
    const auto inferred = inferred_effects_.find(&function);
    const auto bounds = checked_effect_bound(
        function, inferred == inferred_effects_.end() ? empty_effects : inferred->second, false);
    for (const auto &effect : bounds.uses)
        result.function_effects.emplace_back(type_table_.intern(effect));
    std::ranges::sort(result.function_effects);
    return result;
}

bool TypeChecker::c_compatible(TypeId id, bool field) const
{
    id = type_table_.resolve_alias(id);
    const auto &type = type_table_.records[id];
    if (type.kind == HIRType::Kind::Pointer || type.kind == HIRType::Kind::CFunction)
        return true;
    if (type_table_.integer_type(id) || type_table_.float_type(id).value_or(129) <= 64)
        return true;
    if (type.layout && type.layout->scalar_boolean && !type.underlying)
        return true;
    if (type.kind == HIRType::Kind::Array && field && type.array_length) {
        const auto length = concrete_integer(*type.array_length);
        return length && !length->is_zero() && !length->is_negative()
            && c_compatible(type.arguments.front().type_id(), true);
    }
    return type.kind == HIRType::Kind::Named && type.c_layout && !type.underlying
        && type.parameters.empty() && !type.fields.empty();
}

void TypeChecker::check_c_vararg(const Expr &expression, const HIRType &actual)
{
    if (const auto constant = expression_constant(expression); constant && !constant->is_typed()
        && (constant->category() == ConstantExpression::Category::Integer
            || constant->category() == ConstantExpression::Category::Floating)) {
        report(current_file_, "C variadic arguments require an explicit numeric type",
            expression.span);
        return;
    }
    const auto type = resolve_alias(actual);
    const auto id = type_table_.intern(type);
    if (!type_table_.integer_type(id) && type_table_.float_type(id).value_or(129) > 64
        && !(type.layout && type.layout->scalar_boolean && !type.underlying)
        && type.kind != HIRType::Kind::Pointer && type.kind != HIRType::Kind::CFunction)
        report(current_file_, "C variadic arguments require a supported scalar or pointer type",
            expression.span);
    const auto integer = type_table_.integer_type(id);
    const bool promote_integer = integer && integer->bits < 32;
    const bool promote_boolean = type.layout && type.layout->scalar_boolean;
    const bool promote_float = type_table_.float_type(id) == 32;
    if (promote_integer || promote_boolean || promote_float) {
        const auto name = promote_float ? "f64" : "i32";
        const auto target = type_table_.intern(
            builtin_type(types_.at(SymbolKey { core_module, name }).declaration, name));
        facts_.implicit_conversion_sources.insert_or_assign(&expression, id);
        facts_.implicit_conversions.insert_or_assign(&expression, target);
        facts_.expression_types.insert_or_assign(&expression, target);
    }
}

void TypeChecker::validate_pack_use(
    const HIRType &type, std::size_t file, SourceSpan span, SymbolId constrained)
{
    if (type.parameter) {
        if (type.parameter == constrained)
            return;
        const auto found = symbols_.generic_parameters.find(type.parameter);
        if (found != symbols_.generic_parameters.end() && found->second.variadic)
            report(file, "parameter pack requires expansion", span);
        return;
    }
    for (std::size_t i = 0; i < type.arguments.size() - type.tuple_pack; ++i)
        if (type.arguments[i].is_type())
            validate_pack_use(
                type_table_.records[type.arguments[i].type_id()], file, span, constrained);
    for (const auto effect : type.function_effects)
        validate_pack_use(type_table_.records[effect], file, span, constrained);
}

void TypeChecker::validate_func_decl(const FuncDecl &function, std::size_t file_index)
{
    if (function.external_c_abi || function.export_symbol) {
        if (function.export_symbol == "main")
            report(file_index, "C export symbol `main` is reserved for the program entry",
                function.span);
        if (function.uses.has_value())
            report(file_index, "C declarations cannot have effect clauses", function.span);
        if (function.export_symbol
            && (function.owner_target() || !function.generic_parameters.empty()
                || function.c_variadic || function.export_symbol->empty()
                || function.export_symbol->find('\0') != std::string::npos))
            report(file_index,
                "C exports require a non-generic fixed-arity top-level function and a valid symbol",
                function.span);
        for (const auto &parameter : function.parameters)
            if (!c_compatible(facts_.checked_type_expressions.at(&parameter.type)))
                report(file_index, "parameter is not a supported C boundary type", parameter.span);
        if (function.return_type && function.return_type->kind != TypeExpr::Kind::Never
            && !is_unit_type(type_of(*function.return_type))
            && !c_compatible(facts_.checked_type_expressions.at(&*function.return_type)))
            report(file_index, "result is not a supported C boundary type",
                function.return_type->span);
    }
    std::unordered_set<std::string> names;
    const auto generic_parameters = function_type_parameter_names(function);
    const std::unordered_set<std::string> unique_generic_parameters(
        function.generic_parameters.begin(), function.generic_parameters.end());
    if (unique_generic_parameters.size() != function.generic_parameters.size())
        report(file_index, "duplicate function type parameter", function.span);
    if (std::ranges::count(function.generic_parameter_packs, true) > 1)
        report(file_index, "a function can declare only one type parameter pack", function.span);
    for (std::size_t i = 0; i < function.generic_parameter_packs.size(); ++i) {
        if (!function.generic_parameter_packs[i])
            continue;
        const auto id = symbols_.parameters.at(&function)[function_parameter_offset(function) + i];
        if (symbols_.generic_parameters.at(id).kind != GenericParameter::Kind::Type)
            report(
                file_index, "function type pack requires an interface constraint", function.span);
        const bool variadic = !function.parameters.empty() && function.parameters.back().variadic
            && type_of(function.parameters.back().type).parameter == id;
        if (!variadic) {
            const bool tuple_parameter
                = std::ranges::any_of(function.parameters, [&](const Parameter &p) {
                      const auto type = type_of(p.type);
                      return type.tuple_pack
                          && type_table_.records[type.arguments.back().type_id()].parameter == id;
                  });
            if (!tuple_parameter)
                report(file_index,
                    "type parameter pack must be inferred from a trailing tuple expansion or "
                    "variadic parameter",
                    function.span);
            conditional_functions_.insert(&function);
        }
    }
    if (function.generic_parameter_packs.size() != function.generic_parameters.size())
        report(file_index, "function type parameter metadata is inconsistent", function.span);
    if (function.parameter_constraints.size() != function.generic_parameters.size())
        report(file_index, "function type parameter constraints do not match type parameters",
            function.span);
    if (function.is_control && function.return_type.has_value())
        report(file_index, "control cannot declare a result type", function.span);
    if (function.owner_target() && function.external_symbol.has_value())
        report(file_index, "external declarations cannot be methods", function.span);
    if (function.external_symbol.has_value()) {
        if (!symbols_.parameters.at(&function).empty())
            report(
                file_index, "external declarations cannot declare type parameters", function.span);
        if (function.is_control)
            report(file_index, "external declarations cannot be handlers", function.span);
        if (!function.body.empty())
            report(file_index, "external function cannot have a body", function.span);
        if (function.external_symbol->empty())
            report(file_index, "external symbol cannot be empty", function.span);
        if (function.external_symbol->find('\0') != std::string::npos)
            report(file_index, "external symbol cannot contain NUL", function.span);
        if (function.c_variadic && !function.external_c_abi)
            report(file_index, "C variadic declarations require `extern \"C\"`", function.span);
        if (function.external_c_abi
            && std::ranges::any_of(
                function.parameters, [](const auto &parameter) { return parameter.variadic; }))
            report(file_index, "external declarations cannot use Ryo variadic parameters",
                function.span);
    }
    for (const auto &parameter_constraint : function.parameter_constraints) {
        if (parameter_constraint.has_value()) {
            validate_constraint(*parameter_constraint, file_index, generic_parameters);
            validate_interface_constraint(*parameter_constraint, file_index);
        }
    }
    if (function.method_owner) {
        const auto &syntax = *function.method_owner;
        const auto target = type_of(syntax);
        const auto *owner = declaration_for(target);
        if (!owner) {
            report(file_index, "method owner must resolve to a named type", syntax.span);
        } else {
            if (owner->kind == TypeDecl::Kind::Alias)
                report(file_index, "a type alias cannot own methods", syntax.span);
            if (owner->kind == TypeDecl::Kind::Interface)
                report(file_index, "an interface declaration cannot own Type-owned methods",
                    syntax.span);
            if (core_primitive(*owner)
                || module_key(type_decl_file(*owner)) != module_key(file_index))
                report(file_index,
                    "Type-owned method must be declared in the type definition module",
                    function.span);
            if (owner->parameters.size() != function_parameter_offset(function))
                report(file_index, "method owner type parameters do not match the named type",
                    syntax.span);
            if (representation_has_field(*owner, function.name))
                report(file_index, "method name conflicts with a structure field", function.span);
            if (owner->kind == TypeDecl::Kind::Enum
                && std::ranges::any_of(owner->variants,
                    [&](const VariantDecl &variant) { return variant.name == function.name; }))
                report(file_index, "method name conflicts with an enum variant", function.span);
        }
        validate_type(target, file_index, generic_parameters);
    }
    auto method_parameters = generic_parameters;
    if (function.owner_target())
        method_parameters.emplace_back(self_type_name);
    for (const auto &parameter : function.parameters) {
        if (!names.insert(parameter.name).second) {
            report(file_index, "duplicate function parameter `" + parameter.name + "`");
        }
        const auto type = type_of(parameter.type);
        if (!parameter.variadic || !type.parameter)
            validate_pack_use(type, file_index, parameter.span);
        validate_type(type, file_index, method_parameters);
    }
    if (function.return_type.has_value() && function.return_type->kind != TypeExpr::Kind::Never) {
        validate_pack_use(type_of(*function.return_type), file_index, function.return_type->span);
        validate_type(type_of(*function.return_type), file_index, method_parameters);
    }
    validate_effect_bound(function.uses, file_index, method_parameters);
    if (&function == main_function_
        && (!function.parameters.empty() || !function.generic_parameters.empty()
            || function.external_symbol || function.export_symbol
            || (function.return_type
                && !is_unit_type(resolve_alias(function_result_type(function)))))) {
        report(file_index,
            "entry `main` must have signature `func main()` with no parameters, "
            "generic parameters, or non-unit result");
    }
}

bool TypeChecker::interface_constraint(const HIRType &type) const
{
    const auto *decl = declaration_for(resolve_alias(type));
    return decl
        && (decl->kind == TypeDecl::Kind::Interface
            || (decl->kind == TypeDecl::Kind::Alias && decl->underlying
                && decl->underlying->terms.size() > 1));
}

bool TypeChecker::satisfies_interface_constraint(
    const HIRType &type, const HIRType &constraint) const
{
    const auto subject = resolved_type_id(type);
    const auto interface = resolved_type_id(constraint);
    const auto *decl = declaration_for(type_table_.records[interface]);
    if (!decl || decl->kind != TypeDecl::Kind::Interface
        || decl->parameters.size() != type_table_.records[interface].arguments.size())
        return false;
    const InterfaceContext context { .assumed
        =
            [&](Implements bound) {
                return std::ranges::any_of(interface_bounds(type_table_.records[bound.subject]),
                    [&](TypeId id) { return type_table_.equivalent(id, bound.interface); });
            },
        .prerequisites =
            [&](Implements bound) {
                std::vector<Implements> result;
                const auto &owner = type_table_.records[bound.interface];
                for (const auto &prerequisite :
                    interface_prerequisites(owner, type_table_.records[bound.subject]))
                    result.emplace_back(bound.subject, type_table_.intern(prerequisite));
                if (const auto *source = declaration_for(owner)) {
                    TypeSubstitution substitution(
                        type_table_, symbols_.parameters.at(source), owner.arguments);
                    for (const auto id : symbols_.parameters.at(source))
                        for (auto item : bounds(id).interfaces())
                            result.emplace_back(substitution.apply(item.subject),
                                substitution.apply(item.interface));
                }
                return result;
            } };
    return ConstraintEvaluator(type_table_, &symbols_.instances, &context)
        .evaluate({ Implements(subject, interface), { } })
        .satisfied();
}

void TypeChecker::validate_interface_constraint(
    const ConstraintExpr &constraint, std::size_t file_index)
{
    if (constraint.terms.size() != 1)
        return;
    const auto type = type_of(constraint.terms.front());
    const auto resolved = resolve_alias(type);
    if (!interface_constraint(type) && !is_integer_type(resolved)
        && !is_scalar_value(resolved, bool_type_)
        && !type_table_.is_byte_array(type_table_.intern(resolved)))
        report(file_index,
            "generic parameter constraint must name an interface, integer type, bool, or byte "
            "array",
            constraint.span);
}

void TypeChecker::validate_type(const HIRType &type, std::size_t file_index,
    const std::vector<std::string> &parameters, bool constraint_position)
{
    if (type.kind == HIRType::Kind::CFunction || type.kind == HIRType::Kind::Function) {
        for (std::size_t index = 0; index < type.arguments.size(); ++index) {
            const auto id = type.arguments[index].type_id();
            const auto &child = type_table_.records[id];
            if (index == 0 && (is_unit_type(child) || child.kind == HIRType::Kind::Never))
                continue;
            validate_type(child, file_index, parameters);
            if (type.kind == HIRType::Kind::CFunction && !c_compatible(id))
                report(
                    file_index, "C function pointer signature has an unsupported type", type.span);
        }
        if (type.c_variadic && type.arguments.size() < 2)
            report(file_index, "C variadic functions require a fixed parameter", type.span);
        return;
    }
    if (type.kind == HIRType::Kind::Tuple) {
        for (const auto &component : type.arguments)
            validate_type(type_table_.records[component.type_id()], file_index, parameters);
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
        validate_type(
            type_table_.records[type.arguments.front().type_id()], file_index, parameters, false);
        return;
    }
    if (type.kind == HIRType::Kind::Array) {
        const auto length
            = type.array_length.has_value() ? concrete_integer(*type.array_length) : std::nullopt;
        const bool symbolic = type.array_length.has_value() && type.array_length->dependent();
        if (type.arguments.size() != 1 || !type.array_length.has_value()
            || type.array_length->is_boolean()
            || (!symbolic
                && (!length.has_value() || length->is_negative() || !length->fits_unsigned(64)))) {
            report(file_index, "array length must be a nonnegative usize constant", type.span);
            return;
        }
        if (type.array_length && current_function_) {
            auto source = type.span;
            source.file_index = file_index;
            require_constant(
                { Representable(*type.array_length,
                      type_table_.intern(resolve_alias(builtin_type(
                          types_.at(SymbolKey { core_module, "usize" }).declaration, "usize")))),
                    { source } });
        }
        validate_type(
            type_table_.records[type.arguments.front().type_id()], file_index, parameters, false);
        return;
    }
    if (type.kind == HIRType::Kind::Pointer) {
        if (type.arguments.size() != 1) {
            report(file_index, "pointer type requires one pointee type", type.span);
            return;
        }
        if (!type_table_.incomplete(type.arguments.front().type_id()))
            validate_type(type_table_.records[type.arguments.front().type_id()], file_index,
                parameters, false);
        return;
    }
    if (type_table_.incomplete(type_table_.intern(type))) {
        report(file_index,
            resolve_alias(type).kind == HIRType::Kind::Void
                ? "void types can only be used behind pointers"
                : "unknown types can only be used behind pointers",
            type.span);
        return;
    }
    if (type.parameter != 0) {
        if (!type.arguments.empty())
            report(file_index, "type parameter cannot take type arguments", type.span);
        return;
    }
    const auto declaration = type_references_.find(type.symbol);
    if (declaration == type_references_.end())
        report(file_index, "unresolved type `" + type.name + "`", type.span);
    const auto normalized = resolve_alias(type);

    if (interface_constraint(normalized) && !constraint_position) {
        report(
            file_index, "interface name may only be used in a constraint or embedding", type.span);
    }
    // Name resolution checks visibility at the reference site. Substitution can
    // introduce a caller's private types into a different module's generic body.
    if (type.kind == HIRType::Kind::Named) {
        if (declaration != type_references_.end()) {
            const auto &source = *declaration->second->declaration;
            if (source.parameters.size() != type.arguments.size())
                report(file_index, "wrong number of type arguments for `" + type.name + "`",
                    type.span);
            else
                check_generic_arguments(symbols_.parameters.at(&source), type.arguments, type.span);
        }
    }
    for (const auto &argument : type.arguments) {
        if (argument.is_type())
            validate_type(type_table_.records[argument.type_id()], file_index, parameters, false);
    }
}

[[nodiscard]] const TypeDecl &TypeChecker::representation_decl(const TypeDecl &type) const
{
    std::unordered_set<const TypeDecl *> seen;
    const auto *current = &type;
    while (current->kind == TypeDecl::Kind::Alias && current->underlying.has_value()
        && current->underlying->terms.size() == 1
        && current->underlying->terms.front().kind == TypeExpr::Kind::Named) {
        if (!seen.insert(current).second) {
            break;
        }
        // Import indexing can look up enum variants before type binding.
        const auto *found = [&]() -> const TypeDecl * {
            if (facts_.checked_type_expressions.contains(&*current->underlying))
                return declaration_for(type_of(*current->underlying));
            const auto &target = current->underlying->terms.front();
            if (!target.qualifier && std::ranges::contains(current->parameters, target.name))
                return nullptr;
            const auto *ref = lookup_type(target, type_decl_file(*current));
            return ref ? ref->declaration : nullptr;
        }();
        if (found == nullptr || found == current) {
            break;
        }
        current = found;
    }
    return *current;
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
        std::vector<const FuncDecl *> functions;
        for (const auto &file : files_)
            for (const auto &top : file.declarations) {
                const auto *function = std::get_if<FuncDecl>(&top.value);
                if (function == nullptr || function->is_control
                    || function->external_symbol.has_value()
                    || std::ranges::contains(function->generic_parameter_packs, true)
                    || (function->instance && type_of(function->instance->target).tuple_pack)
                    || (!function->parameters.empty() && function->parameters.back().variadic)
                    || symbols_.parameters.at(function).empty() != !generic_functions)
                    continue;
                functions.push_back(function);
            }
        // Reuse dependencies established by semantic checking. Visiting callees
        // first lets inferred rows cross acyclic call chains within one pass.
        const std::unordered_set<const FuncDecl *> members(functions.begin(), functions.end());
        std::unordered_set<const FuncDecl *> visited;
        std::vector<const FuncDecl *> ordered;
        const auto visit = [&](const FuncDecl *function, const auto &self) -> void {
            if (!members.contains(function) || !visited.insert(function).second)
                return;
            if (const auto found = effect_dependencies_.find(function);
                found != effect_dependencies_.end())
                for (const auto *dependency : found->second)
                    self(dependency, self);
            ordered.push_back(function);
        };
        for (const auto *function : functions)
            visit(function, visit);
        for (const auto *function : ordered) {
            effect_dependencies_[function].clear();
            check_function(
                *function, function_sources_.at(symbols_.functions.at(function)).file_index);
            auto &inferred = inferred_effects_[function];
            inferred.uses.clear();
            if (!function->uses)
                inferred.uses = direct_effects_[function].uses;
            inferred_operation_uses_[function] = direct_operation_uses_[function];
        }
    };

    const auto baseline_facts = facts_;
    const auto baseline_diagnostics = diagnostics_.snapshot();
    const auto baseline_predicates = constraints_;
    const auto baseline_effect_dispatches = effect_dispatches_;
    const auto baseline_catch_dispatches = catch_dispatches_;
    const auto baseline_enum_variant_expressions = enum_variant_expressions_;
    const auto baseline_local_value_expressions = local_value_expressions_;
    const auto baseline_checked_generic_arguments = checked_generic_arguments_;
    inferred_effects_.clear();
    inferred_operation_uses_.clear();
    effect_dependencies_.clear();
    signature_facts_ = &baseline_facts;

    constexpr std::size_t maximum_inference_passes = 128;
    for (std::size_t pass = 0; pass < maximum_inference_passes; ++pass) {
        const auto previous_effects = inferred_effects_;
        const auto previous_operation_rows = inferred_operation_uses_;
        const auto clear_selections = [](CheckedExpressions &facts) {
            for (auto &[expression, scope] : facts.handler_selections) {
                static_cast<void>(expression);
                if (scope)
                    scope->bindings.clear();
            }
        };
        clear_selections(facts_);
        for (auto &dispatch : effect_dispatches_)
            clear_selections(dispatch.body);
        diagnostics_.restore(baseline_diagnostics);
        facts_ = baseline_facts;
        constraints_ = baseline_predicates;
        effect_dispatches_ = baseline_effect_dispatches;
        catch_dispatches_ = baseline_catch_dispatches;
        enum_variant_expressions_ = baseline_enum_variant_expressions;
        local_value_expressions_ = baseline_local_value_expressions;
        checked_generic_arguments_ = baseline_checked_generic_arguments;
        direct_effects_.clear();
        direct_operation_uses_.clear();
        handler_checks_.clear();
        generic_call_edges_.clear();
        solved_expression_types_.clear();
        solved_call_arguments_.clear();
        solved_method_arguments_.clear();
        solved_method_owner_arguments_.clear();

        const auto conditional_count = conditional_functions_.size();
        const auto instance_count = function_instances_.size();
        std::vector<InferredEffectBounds> previous_instance_effects;
        std::vector<EffectOperationUses> previous_operation_uses;
        for (const auto &instance : function_instances_) {
            previous_operation_uses.push_back(instance.operation_uses);
            const auto found
                = instance.body.inferred_function_effect_bounds.find(instance.function);
            previous_instance_effects.push_back(
                found == instance.body.inferred_function_effect_bounds.end()
                    ? InferredEffectBounds { }
                    : found->second);
        }
        check_globals();
        visit_functions(true);
        propagate_generic_summaries();
        visit_functions(false);
        check_function_instances(baseline_facts);

        std::unordered_map<const FuncDecl *, EffectRequirements> next_effects;
        for (const auto &file : files_)
            for (const auto &top : file.declarations) {
                const auto *function = std::get_if<FuncDecl>(&top.value);
                if (function == nullptr || function->is_control
                    || std::ranges::contains(function->generic_parameter_packs, true)
                    || function->external_symbol.has_value())
                    continue;
                auto &inferred = next_effects[function];
                if (!function->uses)
                    inferred.uses.insert(direct_effects_[function].uses.begin(),
                        direct_effects_[function].uses.end());
            }
        for (const auto &instance : function_instances_) {
            const auto found
                = instance.body.inferred_function_effect_bounds.find(instance.function);
            if (found != instance.body.inferred_function_effect_bounds.end()) {
                if (!instance.function->uses) {
                    next_effects[instance.function].uses.insert(
                        found->second.uses.begin(), found->second.uses.end());
                }
            }
        }
        bool stable_instances = instance_count == function_instances_.size();
        for (std::size_t i = 0; i < previous_instance_effects.size(); ++i)
            stable_instances &= previous_operation_uses[i] == function_instances_[i].operation_uses
                && previous_instance_effects[i]
                    == function_instances_[i]
                           .body.inferred_function_effect_bounds[function_instances_[i].function];
        const bool stable_operation_uses = direct_operation_uses_ == previous_operation_rows;
        inferred_operation_uses_ = direct_operation_uses_;
        if (next_effects == previous_effects && stable_instances && stable_operation_uses
            && conditional_count == conditional_functions_.size()) {
            inferred_effects_ = std::move(next_effects);
            break;
        }
        inferred_effects_ = std::move(next_effects);
        if (pass + 1 == maximum_inference_passes) {
            for (const auto &[function, effects] : inferred_effects_)
                if (!effects.uses.empty()) {
                    const auto file = std::ranges::find_if(files_, [&](const SourceFile &source) {
                        return std::ranges::any_of(source.declarations, [&](const TopDecl &top) {
                            const auto *candidate = std::get_if<FuncDecl>(&top.value);
                            return candidate == function;
                        });
                    });
                    report(
                        file == files_.end() ? 0 : static_cast<std::size_t>(file - files_.begin()),
                        "effect inference did not converge for `" + function->name + "`",
                        function->span);
                }
        }
    }
    facts_.deferred_functions = conditional_functions_;
    signature_facts_ = nullptr;
}

HIRType TypeChecker::signature_type(const TypeExpr &syntax) const
{
    const auto &facts = signature_facts_ ? *signature_facts_ : facts_;
    return type_table_.records[facts.checked_type_expressions.at(&syntax)];
}
HIRType TypeChecker::signature_type(const ConstraintExpr &syntax) const
{
    const auto &facts = signature_facts_ ? *signature_facts_ : facts_;
    return type_table_.records[facts.checked_type_expressions.at(&syntax)];
}

std::size_t TypeChecker::function_instance(
    const FuncDecl &function, std::size_t arity, const std::vector<GenericArgument> &arguments)
{
    for (std::size_t i = 0; i < function_instances_.size(); ++i)
        if (function_instances_[i].function == &function && function_instances_[i].arity == arity
            && function_instances_[i].specialization_arguments == arguments)
            return i;
    if (function_instances_.size() >= limits::maximum_generic_instances) {
        report(current_file_,
            std::format(
                "generic instance count limit ({}) exceeded", limits::maximum_generic_instances),
            active_span_);
        return 0;
    }
    CheckedFunctionInstance instance;
    instance.function = &function;
    instance.file = function_sources_.at(symbols_.functions.at(&function)).file_index;
    instance.arity = arity;
    instance.specialization_arguments = arguments;
    const auto &ids = symbols_.parameters.at(&function);
    instance.parameters.reserve(ids.size() + arity);
    if (!arguments.empty()) {
        for (std::size_t index = 0; index < ids.size(); ++index)
            instance.bindings.bind(ids[index], arguments[index]);
    }
    for (const auto id : ids) {
        if (!arguments.empty())
            continue;
        const auto parameter = symbols_.generic_parameters.at(id);
        if (!parameter.variadic) {
            instance.parameters.push_back(parameter);
            continue;
        }

        const auto pack_symbol = parameter.symbol;
        std::vector<GenericArgument> elements;
        elements.reserve(arity);
        for (std::size_t i = 0; i < arity; ++i) {
            GenericParameter element_parameter;
            element_parameter.symbol = symbols_.next++;
            HIRType component;
            component.parameter = element_parameter.symbol;
            const auto type = type_table_.intern(component);
            elements.emplace_back(type);
            if (!bounds(pack_symbol).entries().empty()) {
                GenericBindings bindings;
                bindings.types.emplace(pack_symbol, type);
                TypeSubstitution substitution(type_table_, std::move(bindings));
                auto constraints = bounds(pack_symbol);
                constraints.substitute(type_table_, substitution);
                symbols_.bounds.emplace(element_parameter.symbol, std::move(constraints));
            }
            symbols_.generic_parameters.emplace(element_parameter.symbol, element_parameter);
            instance.parameters.push_back(element_parameter);
        }
        instance.bindings.packs.emplace(pack_symbol, std::move(elements));
    }
    TypeSubstitution substitution(type_table_, instance.bindings);
    for (auto &parameter : instance.parameters)
        if (parameter.constant_type)
            parameter.constant_type = substitution.apply(*parameter.constant_type);
    function_instances_.push_back(std::move(instance));
    return function_instances_.size() - 1;
}

std::vector<GenericArgument> TypeChecker::function_instance_arguments(
    const FuncDecl &function, const std::vector<GenericArgument> &arguments) const
{
    const auto &ids = symbols_.parameters.at(&function);
    std::vector<GenericArgument> result;
    result.reserve(arguments.size());
    for (std::size_t index = 0; index < ids.size(); ++index) {
        if (symbols_.generic_parameters.at(ids[index]).variadic) {
            const auto &elements = arguments[index].pack();
            result.insert(result.end(), elements.begin(), elements.end());
        } else {
            result.push_back(arguments[index]);
        }
    }
    return result;
}

CheckedExpressions TypeChecker::body_environment(const CheckedExpressions &outer)
{
    // A separately checked body inherits declarations and lexical values, not
    // expression results belonging to other bodies or earlier expansion items.
    CheckedExpressions result;
    result.global_types = outer.global_types;
    result.global_initializer = outer.global_initializer;
    result.constant_binding_types = outer.constant_binding_types;
    result.constant_binding_values = outer.constant_binding_values;
    result.checked_type_expressions = outer.checked_type_expressions;
    result.parameter_value_types = outer.parameter_value_types;
    result.parameter_packs = outer.parameter_packs;
    return result;
}

void TypeChecker::check_function_instances(const CheckedExpressions &baseline)
{
    auto ordinary = std::move(facts_);
    template_facts_ = &ordinary;
    // Checking can append instances, so index the growing queue and avoid references
    // into its storage while check_function may reallocate it.
    std::size_t index = 0;
    while (index < function_instances_.size()) {
        const auto instance_index = index++;
        const auto *function = function_instances_[instance_index].function;
        const auto file = function_instances_[instance_index].file;
        effect_arguments_ = function_instances_[instance_index].bindings;
        active_generic_parameters_ = function_instances_[instance_index].parameters;
        facts_ = body_environment(baseline);
        TypeSubstitution substitution(type_table_, effect_arguments_);
        for (auto &[syntax, type] : facts_.checked_type_expressions)
            type = substitution.apply(type);
        solved_expression_types_.clear();
        solved_call_arguments_.clear();
        solved_method_arguments_.clear();
        solved_method_owner_arguments_.clear();
        // Isolate instance summaries from the declaration. Only diagnostic
        // origins are shared across instances for inferred interface bounds.
        auto saved_uses = std::exchange(direct_effects_[function].uses, { });
        auto saved_operations = std::exchange(direct_operation_uses_[function], { });
        auto saved_constraints = std::exchange(constraints_[function], { });
        variadic_arity_ = function_instances_[instance_index].arity;
        check_function(*function, file);
        variadic_arity_.reset();
        auto &instance = function_instances_[instance_index];
        instance.operation_uses
            = std::exchange(direct_operation_uses_[function], std::move(saved_operations));
        if (direct_operation_uses_[function].empty())
            direct_operation_uses_.erase(function);
        instance.constraints = std::exchange(constraints_[function], std::move(saved_constraints));
        const auto effects = checked_effect_bound(*function, direct_effects_[function], true);
        direct_effects_[function].uses = std::move(saved_uses);
        if (!function->uses) {
            auto &inferred = facts_.inferred_function_effect_bounds[function];
            for (const auto &effect : effects.uses)
                inferred.uses.push_back(type_table_.intern(effect));
        }
        instance.body = std::move(facts_);
    }
    effect_arguments_ = { };
    template_facts_ = nullptr;
    facts_ = std::move(ordinary);
}

void TypeChecker::record_generic_call_edge(const FuncDecl &caller, const FuncDecl &callee,
    std::vector<GenericArgument> arguments, SourceSpan origin)
{
    if (!callee.parameters.empty() && callee.parameters.back().variadic)
        return;
    auto &edges = generic_call_edges_[&caller];
    const auto found = std::ranges::find_if(edges, [&](const GenericCallEdge &edge) {
        return edge.callee == &callee && edge.arguments == arguments;
    });
    if (found == edges.end()) {
        edges.push_back({ &callee, std::move(arguments), { origin } });
        return;
    }
    if (std::ranges::none_of(found->origins, [&](const SourceSpan &existing) {
            return existing.file_index == origin.file_index
                && existing.begin_offset == origin.begin_offset
                && existing.end_offset == origin.end_offset;
        }))
        found->origins.push_back(origin);
}

void TypeChecker::propagate_generic_summaries()
{
    const auto direct_predicates = constraints_;
    struct WorkItem {
        const FuncDecl *owner = nullptr;
        GenericCallEdge edge;
        std::vector<const FuncDecl *> visited;
    };

    std::vector<WorkItem> work;
    for (const auto &[owner, edges] : generic_call_edges_)
        for (const auto &edge : edges)
            work.push_back({ owner, edge, { owner, edge.callee } });

    const auto merge_origins
        = [](std::vector<SourceSpan> result, const std::vector<SourceSpan> &additional) {
              for (const auto &origin : additional)
                  if (std::ranges::none_of(result, [&](const SourceSpan &existing) {
                          return existing.file_index == origin.file_index
                              && existing.begin_offset == origin.begin_offset
                              && existing.end_offset == origin.end_offset;
                      }))
                      result.push_back(origin);
              return result;
          };
    const auto substitute_argument
        = [&](const GenericArgument &argument, TypeSubstitution &substitution) {
              return substitution.argument(argument);
          };
    const auto same_expansion = [](const WorkItem &left, const WorkItem &right) {
        return left.edge.callee == right.edge.callee && left.edge.arguments == right.edge.arguments
            && left.visited == right.visited;
    };
    // The expansion key includes the visited-function path and is independent
    // of provenance. One semantic expansion can be reached through several
    // source calls; its origins are joined and nested edges are revisited only
    // when that join adds an origin.
    std::unordered_map<const FuncDecl *, std::vector<WorkItem>> processed;
    while (!work.empty()) {
        WorkItem item = std::move(work.back());
        work.pop_back();
        auto &owner_expansions = processed[item.owner];
        const auto found = std::ranges::find_if(owner_expansions,
            [&](const WorkItem &processed_item) { return same_expansion(processed_item, item); });
        if (found != owner_expansions.end()) {
            const auto merged = merge_origins(found->edge.origins, item.edge.origins);
            if (merged.size() == found->edge.origins.size())
                continue;
            found->edge.origins = merged;
            item.edge.origins = merged;
        } else {
            owner_expansions.push_back(item);
        }

        const auto parameters = symbols_.parameters.at(item.edge.callee);
        if (parameters.size() != item.edge.arguments.size())
            continue;
        GenericBindings bindings;
        for (std::size_t index = 0; index < parameters.size(); ++index)
            bindings.bind(parameters[index], item.edge.arguments[index]);
        TypeSubstitution substitution(type_table_, std::move(bindings));

        if (const auto found = direct_predicates.find(item.edge.callee);
            found != direct_predicates.end()) {
            auto constraints = found->second;
            const auto checkpoint = diagnostics_.checkpoint();
            constraints.substitute(type_table_, substitution);
            if (diagnostics_.changed_since(checkpoint)) {
                DiagnosticRecord note(item.edge.origins.front().file_index,
                    item.edge.origins.front(),
                    std::format("while instantiating function {}", item.edge.callee->name));
                note.severity = DiagnosticSeverity::Note;
                diagnostics_.push_back(std::move(note));
            }
            for (const auto &q : type_queries(constraints)) {
                auto origins = merge_origins(item.edge.origins, q.origins);
                if (auto valid = ConstraintEvaluator(type_table_, &symbols_.instances).evaluate(q);
                    !valid.deferred()) {
                    if (valid.failure())
                        report(origins.front().file_index,
                            "generic type requirement is not satisfied", origins.front());
                } else
                    constraints_[item.owner].add(q.payload, origins, type_table_);
            }
            for (auto q : constant_queries(constraints)) {
                q.origins = merge_origins(item.edge.origins, q.origins);
                if (auto valid = ConstraintEvaluator(type_table_, &symbols_.instances).evaluate(q);
                    !valid.deferred()) {
                    if (valid.failure())
                        require_constant(std::move(q));
                } else
                    constraints_[item.owner].add(q.payload, q.origins, type_table_);
            }
        }
        const auto nested = generic_call_edges_.find(item.edge.callee);
        if (nested == generic_call_edges_.end())
            continue;
        for (const auto &edge : nested->second) {
            // A repeated function enters a recursive component. Further
            // symbolic unfolding belongs to concrete instance validation,
            // where each reachable specialization is checked independently.
            if (std::ranges::contains(item.visited, edge.callee))
                continue;
            GenericCallEdge composed;
            composed.callee = edge.callee;
            composed.origins = merge_origins(item.edge.origins, edge.origins);
            composed.arguments.reserve(edge.arguments.size());
            for (const auto &argument : edge.arguments)
                composed.arguments.push_back(substitute_argument(argument, substitution));
            auto visited = item.visited;
            visited.push_back(edge.callee);
            work.push_back({ item.owner, std::move(composed), std::move(visited) });
        }
    }
}

void TypeChecker::validate_effect_contracts()
{
    for (std::size_t file_index = 0; file_index < files_.size(); ++file_index) {
        for (const auto &top : files_[file_index].declarations) {
            const auto *function = std::get_if<FuncDecl>(&top.value);
            if (function == nullptr || function->is_control
                || (!function->parameters.empty()
                    && is_type_pack_parameter(function->parameters.back())))
                continue;
            const auto effects = checked_effect_bound(*function, direct_effects_[function], true);
            if (!function->uses) {
                auto &inferred = facts_.inferred_function_effect_bounds[function];
                for (const auto &effect : effects.uses)
                    inferred.uses.push_back(type_table_.intern(effect));
            }
            if (function == main_function_) {
                std::vector<TypeId> escaping_effects(
                    direct_effects_[function].uses.begin(), direct_effects_[function].uses.end());
                std::ranges::sort(escaping_effects);
                for (const auto effect_id : escaping_effects) {
                    const auto &effect = type_table_.records[effect_id];
                    const auto *declaration = effect.effect_declaration != 0
                        ? symbols_.effect_sources.at(effect.effect_declaration)
                        : nullptr;
                    if (declaration != nullptr && declaration->is_error)
                        continue;
                    report(file_index, "entry `main` leaves effect `" + effect.name + "` unhandled",
                        function->span);
                }
            }
        }
    }
    for (const auto &instance : symbols_.instances.entries) {
        if (instance.methods.empty())
            continue;
        const auto requirements = interface_methods(type_table_.records[instance.interface_type],
            type_table_.records[instance.target_type]);
        const auto &methods = instance.methods;
        for (std::size_t index = 0; index < std::min(requirements.size(), methods.size());
            ++index) {
            const auto source = function_sources_.find(methods[index]);
            if (source == function_sources_.end())
                continue;
            const auto inferred = inferred_effects_.find(source->second.declaration);
            if (inferred == inferred_effects_.end())
                continue;
            const auto &function = *source->second.declaration;
            const auto &function_ids = symbols_.parameters.at(&function);
            const auto offset = function_parameter_offset(function);
            GenericBindings alpha;
            for (std::size_t parameter = 0;
                parameter < requirements[index].generic_parameters.size(); ++parameter) {
                const auto &implementation
                    = symbols_.generic_parameters.at(function_ids[offset + parameter]);
                const auto &contract = requirements[index].generic_parameters[parameter];
                if (implementation.kind == GenericParameter::Kind::Type) {
                    HIRType type;
                    type.parameter = contract.symbol;
                    alpha.types.emplace(implementation.symbol, type_table_.intern(type));
                } else {
                    auto value = ConstantExpression::parameter_value(contract.symbol);
                    if (implementation.kind == GenericParameter::Kind::String)
                        value.string_type = true;
                    else if (implementation.kind == GenericParameter::Kind::Integer
                        && contract.constant_type)
                        value.integer_type
                            = constant_integer_type(type_table_.records[*contract.constant_type]);
                    alpha.constants.emplace(implementation.symbol, std::move(value));
                }
            }
            TypeSubstitution substitution(type_table_, std::move(alpha));
            const auto check_inferred_row
                = [&](const std::unordered_set<TypeId> &row, const std::vector<HIRType> &bounds) {
                      for (const auto key : row) {
                          const auto implementation_bound
                              = resolve_alias(substitution.apply(type_table_.records[key]));
                          if (std::ranges::none_of(bounds, [&](const HIRType &bound) {
                                  return same_type(implementation_bound, resolve_alias(bound));
                              })) {
                              report_effect_bound(function, direct_effects_[&function], key, bounds,
                                  "interface method");
                          }
                      }
                  };
            if (!function.uses)
                check_inferred_row(inferred->second.uses, requirements[index].uses_bounds);
        }
    }
}

const TypeChecker::VarRef *TypeChecker::lookup_variable(
    const Expr &expression, std::size_t file) const
{
    if (expression.kind == Expr::Kind::Selector)
        return resolve_selector(expression, file).module_member.get<VarRef>();
    if (expression.kind != Expr::Kind::Name)
        return nullptr;
    const auto key = expression_symbol(expression, file);
    if (!key)
        return nullptr;
    const auto target = lookup_symbol(*key);
    const auto *variable = std::get_if<const VarRef *>(&target);
    return variable ? *variable : nullptr;
}

const TypeChecker::VarRef *TypeChecker::lookup_global(const Expr &expression) const
{
    const auto *variable = lookup_variable(expression, current_file_);
    return variable && variable->declaration->kind != VarDecl::Kind::Const ? variable : nullptr;
}

std::optional<HIRType> TypeChecker::check_global(const VarRef &global)
{
    const auto *source = global.declaration;
    if (const auto found = facts_.global_types.find(source); found != facts_.global_types.end())
        return type_table_.records[found->second];
    if (!active_globals_.insert(source).second) {
        report(global.file_index, "cyclic global variable initialization", source->span);
        return std::nullopt;
    }
    auto saved_selectors = std::move(selector_resolutions_);
    selector_resolutions_.clear();
    const auto saved_file = std::exchange(current_file_, global.file_index);
    const auto *saved_function = std::exchange(current_function_, &global_initializer_);
    auto saved_scopes = std::move(scopes_);
    auto saved_handlers = std::move(handler_scopes_);
    auto saved_checks = std::move(handler_checks_);
    auto saved_parameters = std::move(active_generic_parameters_);
    auto saved_types = std::move(solved_expression_types_);
    auto saved_calls = std::move(solved_call_arguments_);
    auto saved_methods = std::move(solved_method_arguments_);
    auto saved_method_owner_arguments = std::move(solved_method_owner_arguments_);
    const auto saved_depth = std::exchange(expression_depth_, 0);
    const auto saved_span = active_span_;
    active_span_ = source->span;
    active_span_.file_index = current_file_;
    scopes_ = { { } };
    handler_scopes_.clear();
    handler_checks_.clear();
    active_generic_parameters_.clear();
    const auto checkpoint = diagnostics_.checkpoint();
    std::optional<HIRType> type;
    // A type query on an annotated global does not depend on its initializer.
    if (condition_bindings_ && source->declared_type && source->declared_type->terms.size() == 1
        && !source->declared_type->inferred_length()) {
        type = resolve_type_syntax(*source->declared_type, global.file_index, { });
    } else {
        if (condition_bindings_ && source->expression)
            prepare_query_signatures(*source->expression, global.file_index);
        if (!diagnostics_.changed_since(checkpoint))
            type = check_variable(*source);
        check_handler_dispatches();
    }
    if (condition_bindings_ && diagnostics_.changed_since(checkpoint))
        type.reset();
    if (type) {
        facts_.global_types.emplace(source, type_table_.intern(*type));
        facts_.global_initialization_order.push_back(source);
    }
    active_globals_.erase(source);
    selector_resolutions_ = std::move(saved_selectors);
    current_file_ = saved_file;
    current_function_ = saved_function;
    scopes_ = std::move(saved_scopes);
    handler_scopes_ = std::move(saved_handlers);
    handler_checks_ = std::move(saved_checks);
    active_generic_parameters_ = std::move(saved_parameters);
    solved_expression_types_ = std::move(saved_types);
    solved_call_arguments_ = std::move(saved_calls);
    solved_method_arguments_ = std::move(saved_methods);
    solved_method_owner_arguments_ = std::move(saved_method_owner_arguments);
    expression_depth_ = saved_depth;
    active_span_ = saved_span;
    return type;
}

void TypeChecker::check_globals()
{
    if (globals_.empty())
        return;
    facts_.global_types.clear();
    facts_.global_initialization_order.clear();
    std::unordered_set<ModuleId> visited;
    const auto visit_module = [&](ModuleId module, const auto &self) -> void {
        if (!visited.insert(module).second)
            return;
        for (std::size_t file = 0; file < files_.size(); ++file)
            if (module_key(file) == module)
                for (const auto &import : files_[file].imports)
                    self(import_modules_.at(&import), self);
        for (std::size_t file = 0; file < files_.size(); ++file)
            if (module_key(file) == module)
                for (const auto &top : files_[file].declarations)
                    if (const auto *global = std::get_if<VarDecl>(&top.value);
                        global && global->kind != VarDecl::Kind::Const)
                        check_global(VarRef { global, file });
    };
    for (const auto module : file_modules_)
        visit_module(module, visit_module);
}

void TypeChecker::check_function(const FuncDecl &function, std::size_t file_index)
{
    const auto initial_diagnostics = diagnostics_.size();
    current_file_ = file_index;
    selector_resolutions_.clear();
    current_function_ = &function;
    if (effect_arguments_.types.empty() && effect_arguments_.constants.empty()
        && effect_arguments_.packs.empty()) {
        active_generic_parameters_.clear();
        for (const auto id : symbols_.parameters.at(&function))
            active_generic_parameters_.push_back(symbols_.generic_parameters.at(id));
    }
    current_loop_ = nullptr;
    scopes_.clear();
    scopes_.emplace_back();
    handler_scopes_.clear();
    for (const auto &parameter : function.parameters) {
        add_function_parameter(parameter, function);
    }
    handler_checks_.clear();
    check_block(function.body, false);
    check_handler_dispatches();
    handler_checks_.clear();
    const auto result_type = resolve_alias(function_result_type(function));
    if (diagnostics_.size() == initial_diagnostics && !is_unit_type(result_type)
        && !(conditional_functions_.contains(&function) && !active_generic_parameters_.empty())
        && block_can_fall_through(function.body, facts_)) {
        report(current_file_,
            function.return_type.has_value() && function.return_type->kind == TypeExpr::Kind::Never
                ? "noreturn function may complete normally"
                : "function may exit without returning a value",
            function.span);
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
    bool reachable = true;
    const auto *loop = current_loop_;
    for (const auto &statement : statements) {
        // Continue diagnosing unreachable statements, but do not count a break
        // after a terminating statement as an exit from an unconditional loop.
        check_statement(*statement);
        if (loop && facts_.unconditional_loops.contains(loop)) {
            if (!reachable)
                facts_.loops_with_break.erase(loop);
            else if (!facts_.loops_with_break.contains(loop))
                reachable = statement_can_fall_through(*statement, facts_);
        }
    }
    if (create_scope) {
        scopes_.pop_back();
    }
}

void TypeChecker::refresh_type_syntax(const ConstraintExpr &syntax)
{
    for (const auto &term : syntax.terms)
        refresh_type_syntax(term);
    if (!syntax.inferred_length() && syntax.terms.size() == 1)
        facts_.checked_type_expressions.insert_or_assign(
            &syntax, facts_.checked_type_expressions.at(&syntax.terms.front()));
}

void TypeChecker::refresh_type_syntax(const TypeExpr &syntax)
{
    if (syntax.queried_type
        && is_typeof_type_operand(*syntax.queried_type, current_file_, current_parameters()))
        refresh_type_syntax(*syntax.queried_type);
    else if (syntax.queried_expression)
        refresh_expression_syntax(*syntax.queried_expression);
    if (syntax.element)
        refresh_type_syntax(*syntax.element);
    for (const auto &argument : syntax.generic_arguments)
        refresh_generic_syntax(argument);
    if (!syntax.omitted_array_length) {
        auto type = TypeSubstitution(type_table_, effect_arguments_)
                        .apply(resolve_type_syntax(syntax, current_file_, current_parameters()));
        if (current_function_ && current_function_->owner_target())
            type = bind_self(type, type_of(*current_function_->owner_target()));
        facts_.checked_type_expressions.insert_or_assign(&syntax, type_table_.intern(type));
    }
}

void TypeChecker::refresh_generic_syntax(const GenericArgumentSyntax &syntax)
{
    if (syntax.expansion) {
        auto pack = generic_pack(syntax, current_parameters());
        if (!pack) {
            report(
                current_file_, "generic argument expansion requires a parameter pack", syntax.span);
            return;
        }
        checked_generic_arguments_.insert_or_assign(&syntax, GenericArgument(std::move(*pack)));
        return;
    }
    if (syntax.expression)
        refresh_expression_syntax(*syntax.expression);
    checked_generic_arguments_.insert_or_assign(
        &syntax, resolve_generic_syntax(syntax, current_file_, current_parameters()));
    auto &argument = checked_generic_arguments_.at(&syntax);
    TypeSubstitution substitution(type_table_, effect_arguments_);
    argument = substitution.argument(argument);
}

void TypeChecker::refresh_expression_syntax(const Expr &expression)
{
    // Parenthesized arguments retain both parses until the callee is resolved.
    // Ordinary call arguments must not be resolved as generic arguments.
    if (expression.kind != Expr::Kind::Call)
        for (const auto &argument : expression.generic_arguments)
            refresh_generic_syntax(argument);
    if (expression.type_expression)
        refresh_type_syntax(*expression.type_expression);
    for (const auto &child : expression.children)
        refresh_expression_syntax(*child);
    if (expression.handler)
        refresh_expression_syntax(*expression.handler);
    for (const auto &clause : expression.catch_clauses) {
        if (!clause)
            continue;
        if (clause->operation)
            refresh_expression_syntax(*clause->operation);
        if (clause->value)
            refresh_expression_syntax(*clause->value);
        if (clause->body && block_can_fall_through(*clause->body, facts_)
            && !clause->body->empty()) {
            const auto &last = *clause->body->back();
            if (last.kind == Stmt::Kind::Expression && last.expression)
                refresh_expression_syntax(*last.expression);
        }
    }
}

std::optional<HIRType> TypeChecker::check_variable(const VarDecl &declaration)
{
    if (declaration.alignment)
        object_alignments_[&declaration] = alignment_value(
            declaration.alignment, current_file_, current_parameters(), declaration.span);
    else
        object_alignments_[&declaration] = std::nullopt;
    facts_.object_alignments[&declaration] = object_alignments_[&declaration];
    const auto &declared_type = declaration.declared_type;
    const auto *expression = declaration.expression.get();
    if (declared_type)
        refresh_type_syntax(*declared_type);
    auto declared = declared_type.has_value() && declared_type->terms.size() == 1
            && !(declared_type->terms.front().kind == TypeExpr::Kind::Array
                && declared_type->inferred_length())
        ? std::optional<HIRType> { type_of(*declared_type) }
        : std::nullopt;
    if (declared_type.has_value() && declared_type->terms.front().kind == TypeExpr::Kind::Array
        && declared_type->inferred_length()) {
        HIRType array;
        array.kind = HIRType::Kind::Array;
        array.arguments.emplace_back(
            type_table_.intern(type_of(*declared_type->terms.front().element)));
        array.span = declared_type->span;
        declared = std::move(array);
    }
    if (declared.has_value() && bool(current_function_->owner_target()))
        declared = bind_self(*declared, type_of(*current_function_->owner_target()));
    if (declared_type && current_function_ != &global_initializer_
        && !declared_type->inferred_length()) {
        if (declared_type->terms.size() > 1 || (declared && interface_constraint(*declared))) {
            const auto checkpoint = diagnostics_.checkpoint();
            validate_constraint(
                *declared_type, current_file_, function_type_parameter_names(*current_function_));
            auto constraint = expand_constraint(checked_constraint(*declared_type));
            if (!expression) {
                report(current_file_, "local interface constraint requires an initializer",
                    declared_type->span);
                return std::nullopt;
            }
            auto inferred = infer_expression(*expression);
            if (!inferred || diagnostics_.changed_since(checkpoint))
                return std::nullopt;
            for (auto term : constraint)
                if (!satisfies_interface_constraint(*inferred, type_table_.records[term])) {
                    report(current_file_,
                        std::format("type `{}` does not satisfy interface constraint `{}`",
                            type_table_.display(type_table_.intern(*inferred)),
                            type_table_.display(term)),
                        expression->span);
                    return std::nullopt;
                }
            facts_.checked_type_expressions.insert_or_assign(
                &*declared_type, type_table_.intern(*inferred));
            return inferred;
        }
    }
    if (declared.has_value() && declared_type.has_value()
        && !(declared_type->terms.front().kind == TypeExpr::Kind::Array
            && declared_type->inferred_length()))
        facts_.checked_type_expressions.insert_or_assign(
            &*declared_type, type_table_.intern(*declared));
    if (!expression) {
        if (declared_type.has_value() && declared_type->terms.front().kind == TypeExpr::Kind::Array
            && declared_type->inferred_length()) {
            report(current_file_, "inferred array length requires an initializer",
                declared_type->span);
        } else if (declared.has_value()) {
            validate_type(
                *declared, current_file_, function_type_parameter_names(*current_function_));
            return declared;
        }
        return std::nullopt;
    }
    auto actual = infer_expression(*expression,
        declared.has_value()
                && (declared->kind != HIRType::Kind::Array || declared->array_length.has_value())
            ? &*declared
            : nullptr,
        ExpectedTypeDiagnosticOwner::Caller);
    if (declared.has_value() && declared->kind == HIRType::Kind::Array
        && !declared->array_length.has_value() && actual.has_value()
        && actual->kind == HIRType::Kind::Array && actual->arguments.size() == 1
        && actual->array_length.has_value()) {
        declared->array_length = actual->array_length;
        if (declared->arguments.size() == 1
            && !same_or_deferred_type(type_table_.records[declared->arguments.front().type_id()],
                type_table_.records[actual->arguments.front().type_id()]))
            report_type_mismatch(current_file_, "inferred array element",
                type_table_.records[declared->arguments.front().type_id()],
                type_table_.records[actual->arguments.front().type_id()], expression->span);
        facts_.checked_type_expressions.insert_or_assign(
            &*declared_type, type_table_.intern(*declared));
    }
    if (declared.has_value()) {
        const auto &expected = *declared;
        if (!actual.has_value())
            return std::nullopt;
        if (!same_or_deferred_type(*actual, expected)) {
            report_type_mismatch(current_file_,
                current_function_ == &global_initializer_ ? "global initializer"
                                                          : "local initializer",
                expected, *actual, expression->span);
        }
        return expected;
    } else if (actual.has_value()) {
        return actual;
    }
    return std::nullopt;
}

void TypeChecker::check_statement(const Stmt &statement)
{
    SpanScope span_scope { active_span_, active_span_ };
    active_span_ = statement.span;
    active_span_.file_index = current_file_;
    if (statement.pattern && statement.pattern->enum_type.has_value())
        refresh_type_syntax(*statement.pattern->enum_type);
    switch (statement.kind) {
    case Stmt::Kind::Declaration: {
        const auto &declaration = *statement.declaration;
        if (declaration.kind == VarDecl::Kind::Const) {
            const auto checkpoint = diagnostics_.checkpoint();
            const auto value = check_const_binding(*declaration.expression,
                declaration.declared_type, current_file_, current_parameters());
            if (value && !diagnostics_.changed_since(checkpoint)) {
                if (value->is_typed()) {
                    facts_.constant_binding_types.insert_or_assign(
                        &declaration, type_table_.intern(constant_type(*value)));
                    facts_.constant_binding_values.insert_or_assign(&declaration, *value);
                }
                if (!scopes_.back()
                        .emplace(declaration.name,
                            LocalBinding { value->is_typed()
                                    ? std::optional { type_table_.intern(constant_type(*value)) }
                                    : std::nullopt,
                                *value, true, &declaration })
                        .second)
                    report(current_file_, "duplicate local name `" + declaration.name + "`");
            } else {
                add_poisoned_local(declaration.name);
            }
        } else {
            const auto checkpoint = diagnostics_.checkpoint();
            const auto type = check_variable(declaration);
            if (type && !diagnostics_.changed_since(checkpoint))
                add_local(declaration.name, *type, declaration.kind == VarDecl::Kind::Let);
            else
                add_poisoned_local(declaration.name);
        }
        break;
    }
    case Stmt::Kind::Assignment: {
        if (statement.assignment_operator != SyntaxOperator::Assign) {
            const auto operation = resolve_scalar_operator(statement.assignment_operator);
            const auto type = infer_binary(operation, *statement.expression,
                *statement.second_expression, statement.span, true);
            if (type) {
                const auto &target = *statement.expression;
                if (target.kind == Expr::Kind::Name && is_local_name(target.value)
                    && local_binding(target.value)->constant) {
                    report(current_file_, DiagnosticCode::AssignmentTargetDeclaredConst,
                        target.span, { target.value });
                } else if (const auto *constant = lookup_constant_binding(target)) {
                    report(current_file_, DiagnosticCode::AssignmentTargetDeclaredConst,
                        target.span, { constant->name });
                } else if (const auto *constant = constant_location_root(target)) {
                    report(current_file_, DiagnosticCode::AssignmentTargetDeclaredConst,
                        target.span, { constant->name });
                } else if (!is_location(target)) {
                    report(current_file_, DiagnosticCode::AssignmentTargetNotLocation, target.span);
                } else if (is_read_only(target)) {
                    report(current_file_, DiagnosticCode::AssignmentTargetReadOnly, target.span);
                }
            }
            facts_.assignment_operators.insert_or_assign(&statement, operation);
            break;
        }
        const auto saved_assignment_target = std::exchange(inferring_assignment_target_, true);
        const auto left = infer_expression(*statement.expression);
        inferring_assignment_target_ = saved_assignment_target;
        if (left) {
            const auto &target = *statement.expression;
            if (target.kind == Expr::Kind::Name && is_local_name(target.value)
                && local_binding(target.value)->constant) {
                report(current_file_, DiagnosticCode::AssignmentTargetDeclaredConst, target.span,
                    { target.value });
            } else if (const auto *constant = lookup_constant_binding(target)) {
                report(current_file_, DiagnosticCode::AssignmentTargetDeclaredConst, target.span,
                    { constant->name });
            } else if (const auto *constant = constant_location_root(target)) {
                report(current_file_, DiagnosticCode::AssignmentTargetDeclaredConst, target.span,
                    { constant->name });
            } else if (!is_location(target)) {
                report(current_file_, DiagnosticCode::AssignmentTargetNotLocation, target.span);
            } else if (is_read_only(target)) {
                report(current_file_, DiagnosticCode::AssignmentTargetReadOnly, target.span);
            }
        }
        const auto *expected = left && left->kind != HIRType::Kind::Never ? &*left : nullptr;
        const auto right = infer_expression(
            *statement.second_expression, expected, ExpectedTypeDiagnosticOwner::Caller);
        if (left.has_value() && right.has_value() && !same_or_deferred_type(*left, *right)) {
            report_type_mismatch(
                current_file_, "assignment", *left, *right, statement.second_expression->span);
        }
        break;
    }
    case Stmt::Kind::Block:
        check_block(statement.body, true);
        break;
    case Stmt::Kind::Defer: {
        const auto &call = *statement.expression;
        const auto outer = std::exchange(branch_context_, BranchContext::Runtime);
        const auto type = infer_expression(call);
        branch_context_ = outer;
        if (!type)
            break;
        const auto resolved = facts_.resolved_expressions.find(
            call.children.empty() ? &call : &call.children.front()->reference());
        const bool function = resolved != facts_.resolved_expressions.end()
            && (resolved->second.function || resolved->second.interface_call);
        const auto checked_call = facts_.resolved_expressions.find(&call);
        const bool indirect = checked_call != facts_.resolved_expressions.end()
            && checked_call->second.indirect_call;
        const bool builtin = call.kind == Expr::Kind::Call && !call.children.empty()
            && call.children.front()->kind == Expr::Kind::Name
            && call.children.front()->value == "panic";
        if (call.kind != Expr::Kind::Call
            || (!function && !indirect && !builtin && !facts_.effect_calls.contains(&call)))
            report(current_file_, "defer requires an executable call", call.span);
        break;
    }
    case Stmt::Kind::Expression:
        infer_expression(*statement.expression);
        break;
    case Stmt::Kind::If:
    case Stmt::Kind::While:
        check_conditional_statement(statement);
        break;
    case Stmt::Kind::CompileTimeExpansion: {
        if (!valid_expansion_bindings(statement))
            break;
        std::vector<TypeId> elements;
        if (const auto *pack = runtime_pack(*statement.expression))
            elements = facts_.parameter_packs.at(pack);
        else {
            const auto iterable_type = infer_expression(*statement.expression);
            if (!iterable_type)
                break;
            const auto tuple = resolve_alias(*iterable_type);
            if (tuple.kind != HIRType::Kind::Tuple) {
                report(current_file_,
                    "compile-time expansion requires a parameter pack or tuple value",
                    statement.expression->span);
                break;
            }
            for (const auto &element : tuple.arguments)
                elements.emplace_back(element.type_id());
        }

        auto outer_facts = std::move(facts_);
        auto outer_expression_types = std::move(solved_expression_types_);
        auto outer_selector_resolutions = std::move(selector_resolutions_);
        auto outer_call_arguments = std::move(solved_call_arguments_);
        auto outer_method_arguments = std::move(solved_method_arguments_);
        auto outer_method_owner_arguments = std::move(solved_method_owner_arguments_);
        auto outer_generic_arguments = std::move(checked_generic_arguments_);
        const auto outer_expression_depth = std::exchange(expression_depth_, 0);
        std::vector<CheckedCompileTimeExpansionIteration> iterations;
        iterations.reserve(elements.size());
        for (unsigned int item_type_id : elements) {
            facts_ = body_environment(outer_facts);
            solved_expression_types_.clear();
            selector_resolutions_.clear();
            solved_call_arguments_.clear();
            solved_method_arguments_.clear();
            solved_method_owner_arguments_.clear();
            checked_generic_arguments_ = outer_generic_arguments;
            expression_depth_ = 0;
            scopes_.emplace_back();
            bind_expansion_index(statement, iterations.size());
            if (statement.expansion_item != "_")
                scopes_.back().emplace(statement.expansion_item, LocalBinding { item_type_id });
            const auto *outer_loop = std::exchange(current_loop_, &statement);
            check_block(statement.body, true);
            current_loop_ = outer_loop;
            scopes_.pop_back();
            outer_facts.deferred_functions.insert(
                facts_.deferred_functions.begin(), facts_.deferred_functions.end());
            iterations.push_back(
                { item_type_id, std::make_shared<CheckedExpressions>(std::move(facts_)) });
        }
        facts_ = std::move(outer_facts);
        facts_.compile_time_expansions.insert_or_assign(&statement, std::move(iterations));
        solved_expression_types_ = std::move(outer_expression_types);
        selector_resolutions_ = std::move(outer_selector_resolutions);
        solved_call_arguments_ = std::move(outer_call_arguments);
        solved_method_arguments_ = std::move(outer_method_arguments);
        solved_method_owner_arguments_ = std::move(outer_method_owner_arguments);
        checked_generic_arguments_ = std::move(outer_generic_arguments);
        expression_depth_ = outer_expression_depth;
        break;
    }
    case Stmt::Kind::Switch:
        check_switch(statement);
        break;
    case Stmt::Kind::Break:
    case Stmt::Kind::Continue:
        if (!current_loop_)
            report(current_file_, "loop control statement is outside a loop");
        else if (statement.kind == Stmt::Kind::Break)
            facts_.loops_with_break.insert(current_loop_);
        break;
    case Stmt::Kind::Return:
        check_return(statement);
        break;
    }
}

[[nodiscard]] bool TypeChecker::block_can_fall_through(
    const std::vector<StmtPtr> &statements, const CheckedExpressions &facts) const
{
    bool falls_through = true;
    for (const auto &statement : statements) {
        if (!falls_through) {
            break;
        }
        falls_through = statement_can_fall_through(*statement, facts);
    }
    return falls_through;
}

[[nodiscard]] bool TypeChecker::statement_can_fall_through(
    const Stmt &statement, const CheckedExpressions &facts) const
{
    if (const auto selected = facts.selected_branches.find(&statement);
        selected != facts.selected_branches.end())
        return !selected->second || block_can_fall_through(*selected->second, facts);
    switch (statement.kind) {
    case Stmt::Kind::Return:
    case Stmt::Kind::Break:
    case Stmt::Kind::Continue:
        return false;
    case Stmt::Kind::If:
        return statement.else_body.empty() || block_can_fall_through(statement.body, facts)
            || block_can_fall_through(statement.else_body, facts);
    case Stmt::Kind::Switch: {
        if (statement.cases.empty()) {
            return true;
        }
        if (!statement.expression)
            return true;
        const auto found = facts.expression_types.find(statement.expression.get());
        if (found == facts.expression_types.end())
            return true;
        const bool enum_switch = find_enum(type_table_.records[found->second]) != nullptr;
        const bool has_default = std::ranges::any_of(
            statement.cases, [](const SwitchCase &clause) { return clause.wildcard; });
        const auto *enum_type = find_enum(type_table_.records[found->second]);
        const bool exhaustive_enum = enum_type != nullptr && !has_default
            && std::ranges::all_of(enum_type->variants, [&](const auto &variant) {
                   return std::ranges::any_of(statement.cases, [&](const auto &clause) {
                       if (!clause.pattern)
                           return false;
                       if (const auto resolved = facts.resolved_patterns.find(&*clause.pattern);
                           resolved != facts.resolved_patterns.end())
                           return resolved->second == &variant;
                       return clause.pattern->variant == variant.name;
                   });
               });
        if (!enum_switch && !has_default)
            return true;
        if (enum_switch && !has_default && !exhaustive_enum)
            return true;
        for (const auto &clause : statement.cases) {
            if (block_can_fall_through(clause.body, facts)) {
                return true;
            }
        }
        return false;
    }
    case Stmt::Kind::Block:
        return block_can_fall_through(statement.body, facts);
    case Stmt::Kind::Defer:
        // The deferred invocation does not execute at registration.
        for (std::size_t i = 1; i < statement.expression->children.size(); ++i) {
            const auto found = facts.expression_types.find(statement.expression->children[i].get());
            if (found != facts.expression_types.end()
                && type_table_.records[found->second].kind == HIRType::Kind::Never)
                return false;
        }
        return true;
    case Stmt::Kind::Declaration: {
        const auto &declaration = *statement.declaration;
        if (declaration.kind == VarDecl::Kind::Const)
            return true;
        const auto found = facts.expression_types.find(declaration.expression.get());
        return found == facts.expression_types.end()
            || type_table_.records[found->second].kind != HIRType::Kind::Never;
    }
    case Stmt::Kind::CompileTimeExpansion: {
        const auto expansion = facts.compile_time_expansions.find(&statement);
        if (expansion == facts.compile_time_expansions.end() || expansion->second.empty())
            return true;
        const auto &iterations = expansion->second;
        const auto contains_control
            = [&](const std::vector<StmtPtr> &body, const CheckedExpressions &checked,
                  const auto &self) -> bool {
            bool falls_through = true;
            for (const auto &node : body) {
                if (!falls_through)
                    break;
                if (node->kind == Stmt::Kind::Break || node->kind == Stmt::Kind::Continue)
                    return true;
                if (node->kind == Stmt::Kind::While
                    || node->kind == Stmt::Kind::CompileTimeExpansion) {
                    falls_through = statement_can_fall_through(*node, checked);
                    continue;
                }
                if (const auto selection = checked.selected_branches.find(node.get());
                    selection != checked.selected_branches.end()) {
                    if (selection->second && self(*selection->second, checked, self))
                        return true;
                    falls_through = statement_can_fall_through(*node, checked);
                    continue;
                }
                if (self(node->body, checked, self) || self(node->else_body, checked, self))
                    return true;
                for (const auto &clause : node->cases)
                    if (self(clause.body, checked, self))
                        return true;
                falls_through = statement_can_fall_through(*node, checked);
            }
            return false;
        };
        bool falls_through = false;
        for (const auto &iteration : iterations) {
            if (!iteration.body) {
                falls_through = true;
                break;
            }
            if (block_can_fall_through(statement.body, *iteration.body)
                || contains_control(statement.body, *iteration.body, contains_control)) {
                falls_through = true;
                break;
            }
        }
        return falls_through;
    }
    case Stmt::Kind::While:
        if (facts.unconditional_loops.contains(&statement))
            return facts.loops_with_break.contains(&statement);
        [[fallthrough]];
    case Stmt::Kind::Assignment:
    case Stmt::Kind::Expression:
        if (statement.expression != nullptr) {
            const auto found = facts.expression_types.find(statement.expression.get());
            if (found != facts.expression_types.end()
                && type_table_.records[found->second].kind == HIRType::Kind::Never) {
                return false;
            }
        }
        if (statement.second_expression != nullptr) {
            const auto found = facts.expression_types.find(statement.second_expression.get());
            if (found != facts.expression_types.end()
                && type_table_.records[found->second].kind == HIRType::Kind::Never) {
                return false;
            }
        }
        return true;
    }
    return true;
}

void TypeChecker::add_local(const std::string &name, const HIRType &type, bool read_only)
{
    if (!scopes_.back()
            .emplace(
                name, LocalBinding { type_table_.intern(type), std::nullopt, read_only, nullptr })
            .second) {
        report(current_file_, "duplicate local name `" + name + "`");
    }
}

bool TypeChecker::valid_expansion_bindings(const Stmt &statement)
{
    if (statement.expansion_item == "_" || statement.expansion_index != statement.expansion_item)
        return true;
    report(
        current_file_, "duplicate local name `" + statement.expansion_item + "`", statement.span);
    return false;
}

void TypeChecker::bind_expansion_index(const Stmt &statement, std::size_t index)
{
    if (!statement.expansion_index || *statement.expansion_index == "_")
        return;
    const auto &name = *statement.expansion_index;
    const auto type
        = builtin_type(types_.at(SymbolKey { core_module, "usize" }).declaration, "usize");
    auto value = contextualize_constant(
        ConstantExpression::integer_value(BigInt(static_cast<std::int64_t>(index))), type);
    const auto id = type_table_.intern(type);
    scopes_.back().emplace(name, LocalBinding { id, value, true });
    if (executing_constant_)
        constant_frames_.back().emplace(name, ConstantFrameBinding { value, id });
}

void TypeChecker::add_function_parameter(const Parameter &parameter, const FuncDecl &function)
{
    auto type = parameter_value_type(parameter, &function);
    if (function.owner_target())
        type = bind_self(type, type_of(*function.owner_target()));
    add_local(parameter.name, type);
    if (parameter.variadic)
        scopes_.back().at(parameter.name).pack = &parameter;
    if (const auto found = symbols_.constant_parameters.find(&parameter);
        found != symbols_.constant_parameters.end()) {
        auto value = ConstantExpression::parameter_value(found->second);
        const auto &generic = symbols_.generic_parameters.at(found->second);
        if (generic.kind == GenericParameter::Kind::String) {
            value.string_type = true;
            value.result_type = type_table_.intern(type);
        } else {
            value.integer_type = constant_integer_type(type);
        }
        auto &local = scopes_.back().at(parameter.name);
        local.constant = TypeSubstitution(type_table_, effect_arguments_).constant(value);
        local.read_only = true;
    }
}

void TypeChecker::add_poisoned_local(const std::string &name)
{
    if (!scopes_.back()
            .emplace(name,
                LocalBinding {
                    std::nullopt, std::nullopt, false, nullptr, SemanticState::Poisoned })
            .second) {
        report(current_file_, "duplicate local name `" + name + "`");
    }
}

void TypeChecker::check_condition(const Expr &expression)
{
    const auto type = infer_expression(expression);
    if (type.has_value() && type->kind != HIRType::Kind::Never
        && !boolean_or_deferred_type(*type)) {
        report_type_mismatch(current_file_, "condition", builtin_type(bool_type_, bool_type_->name),
            *type, expression.span);
    }
}

std::optional<ConstantExpression> TypeChecker::control_constant(const Expr &expression)
{
    auto value = resolve_constant_syntax(
        expression, current_file_, current_parameters(), ConstantContext::Condition);
    if (value)
        *value = TypeSubstitution(type_table_, effect_arguments_).constant(*value);
    return value;
}

void TypeChecker::check_selected_block(const Stmt &statement, const std::vector<StmtPtr> *body)
{
    facts_.selected_branches.emplace(&statement, body);
    if (!body)
        return;
    const auto outer = branch_context_;
    if (outer != BranchContext::Runtime)
        branch_context_ = BranchContext::Selected;
    scopes_.emplace_back();
    if (const auto payload = facts_.selected_payloads.find(&statement);
        payload != facts_.selected_payloads.end()) {
        const auto *pattern = payload->second.first;
        add_local(
            *pattern->binding, type_table_.records[facts_.resolved_pattern_payloads.at(pattern)]);
    }
    check_block(*body, false);
    scopes_.pop_back();
    branch_context_ = outer;
}

void TypeChecker::check_conditional_statement(const Stmt &statement)
{
    const auto &expression = *statement.expression;
    const auto checkpoint = diagnostics_.checkpoint();
    const auto value = statement.pattern ? std::nullopt : control_constant(expression);
    if (diagnostics_.changed_since(checkpoint))
        return;
    const bool loop = statement.kind == Stmt::Kind::While;
    if (value) {
        if (value->dependent() && !active_generic_parameters_.empty() && value->is_boolean()) {
            defer_current_function();
            return;
        }
        const auto selected = evaluate_condition(*value, expression.span, loop ? "while" : "if");
        if (!selected)
            return;
        if (!loop || !*selected) {
            check_selected_block(statement,
                *selected                         ? &statement.body
                    : statement.else_body.empty() ? nullptr
                                                  : &statement.else_body);
            return;
        }
        facts_.unconditional_loops.insert(&statement);
    }
    const auto outer = std::exchange(branch_context_, BranchContext::Runtime);
    if (statement.pattern)
        check_if_case(statement);
    else {
        if (!value)
            check_condition(expression);
        const auto *outer_loop = current_loop_;
        if (loop)
            current_loop_ = &statement;
        check_block(statement.body, true);
        current_loop_ = outer_loop;
    }
    if (!loop)
        check_block(statement.else_body, true);
    branch_context_ = outer;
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
    const VariantDecl *variant = nullptr;
    if (pattern.enum_type.has_value()) {
        const auto matched_type = type_of(*pattern.enum_type);
        const auto *matched_ref = type_ref(matched_type);
        if (matched_ref != nullptr && matched_ref->declaration->is_private
            && module_key(matched_ref->file_index) != module_key(current_file_)) {
            report(current_file_, "private type cannot be referenced from another module",
                matched_type.span);
            return std::nullopt;
        }
        if ((!pattern.enum_type->qualifier && is_local_name(pattern.enum_type->name))
            || find_enum(matched_type) != &enum_type
            || (!matched_type.arguments.empty()
                && !same_type(resolve_alias(matched_type), inspected))) {
            report_type_mismatch(current_file_, std::format("{} enum value", context), inspected,
                matched_type, matched_type.span);
            return std::nullopt;
        }
        variant = find_variant(enum_type, pattern.variant);
    } else if (current_file_ < imported_symbols_.size()) {
        const auto found = imported_symbols_[current_file_].find(pattern.variant);
        const auto *imported = found == imported_symbols_[current_file_].end()
            ? nullptr
            : std::get_if<ImportedVariant>(&found->second.target);
        if (imported != nullptr) {
            if (imported->enum_declaration != &enum_type) {
                report(current_file_,
                    std::format("{} enum variant type mismatch: expected `{}`, got `{}`", context,
                        enum_type.name, imported->enum_declaration->name),
                    pattern.variant_span);
                return std::nullopt;
            }
            variant = imported->variant;
        }
    }
    if (variant == nullptr) {
        report(current_file_,
            "unknown " + std::string(context) + " variant `" + pattern.variant + "`",
            pattern.variant_span);
        return std::nullopt;
    }
    facts_.resolved_patterns.insert_or_assign(&pattern, variant);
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
        result.payload_type
            = substitute_payload(inspected, member_type(enum_type, *variant->payload));
    if (result.payload_type.has_value())
        facts_.resolved_pattern_payloads[&pattern] = type_table_.intern(*result.payload_type);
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
    const auto expected = handler_result_type_.value_or(function_result_type(*current_function_));
    const auto bound_expected = current_function_->owner_target()
        ? bind_self(expected, type_of(*current_function_->owner_target()))
        : expected;
    if (!statement.expression) {
        if (bound_expected.kind == HIRType::Kind::Never) {
            report(current_file_, "noreturn function cannot return normally");
        } else if (!same_or_deferred_type(bound_expected, unit_type())) {
            report(current_file_, "return expression is required");
        }
        return;
    }
    const auto actual = infer_expression(
        *statement.expression, &bound_expected, ExpectedTypeDiagnosticOwner::Caller);
    if (actual.has_value() && actual->kind != HIRType::Kind::Never) {
        if (bound_expected.kind == HIRType::Kind::Never)
            report(current_file_, "noreturn function cannot return normally");
        else if (!same_or_deferred_type(*actual, bound_expected))
            report_type_mismatch(
                current_file_, "return", bound_expected, *actual, statement.expression->span);
    }
}

void TypeChecker::check_switch(const Stmt &statement)
{
    const auto checkpoint = diagnostics_.checkpoint();
    auto value = control_constant(*statement.expression);
    if (diagnostics_.changed_since(checkpoint))
        return;
    if (value) {
        if (value->dependent() && !active_generic_parameters_.empty()) {
            defer_current_function();
            return;
        }
        const auto *selected = select_constant_case(statement, *value);
        if (diagnostics_.changed_since(checkpoint))
            return;
        if (!selected || !selected->pattern || !selected->pattern->binding
            || !facts_.resolved_pattern_payloads.contains(&*selected->pattern)) {
            check_selected_block(statement, selected ? &selected->body : nullptr);
            return;
        }
        const auto &pattern = *selected->pattern;
        facts_.selected_payloads.emplace(
            &statement, std::pair { &pattern, *value->elements.front() });
        check_selected_block(statement, &selected->body);
        return;
    }
    const auto outer = std::exchange(branch_context_, BranchContext::Runtime);
    check_runtime_switch(statement);
    branch_context_ = outer;
}

void TypeChecker::check_runtime_switch(const Stmt &statement)
{
    const auto inspected = infer_expression(*statement.expression);
    if (!inspected.has_value()) {
        return;
    }
    const auto *enum_type = find_enum(*inspected);
    if (enum_type == nullptr) {
        const auto resolved = resolve_alias(*inspected);
        if (type_table_.float_type(type_table_.intern(resolved))) {
            report(current_file_, "value switch requires an integer or bool value",
                statement.expression->span);
            return;
        }
        std::vector<std::pair<ConstantExpression, SourceSpan>> seen;
        bool has_default = false;
        for (std::size_t index = 0; index < statement.cases.size(); ++index) {
            const auto &clause = statement.cases[index];
            if (clause.wildcard) {
                if (has_default)
                    report(current_file_, "duplicate switch default case", statement.span);
                has_default = true;
                check_block(clause.body, true);
                continue;
            }
            if (!clause.value) {
                report(current_file_, "value switch case must be a constant expression",
                    clause.pattern ? clause.pattern->span : statement.span);
                continue;
            }
            const auto value = check_switch_case_value(*clause.value, *inspected);
            if (!value)
                continue;
            bool duplicate = false;
            for (const auto &[previous, previous_span] : seen) {
                if (value->identity() == previous.identity()) {
                    report(current_file_, "duplicate switch case value", clause.value->span);
                    duplicate = true;
                    break;
                }
                if (value->dependent() || previous.dependent())
                    require_constant(
                        { BinaryConstantConstraint(
                              BinaryConstantConstraint::Kind::NotEqual, *value, previous),
                            { previous_span, clause.value->span } });
            }
            if (duplicate)
                continue;
            seen.emplace_back(*value, clause.value->span);
            facts_.switch_case_values.insert_or_assign(&clause, *value);
            check_block(clause.body, true);
        }
        return;
    }
    std::unordered_set<std::string> seen;
    bool has_default = false;
    for (std::size_t index = 0; index < statement.cases.size(); ++index) {
        const auto &clause = statement.cases[index];
        if (clause.wildcard) {
            if (has_default)
                report(current_file_, "duplicate switch default case", statement.span);
            has_default = true;
            check_block(clause.body, true);
            continue;
        }
        if (!clause.pattern) {
            report(current_file_, "enum switch case must be an enum pattern",
                clause.value ? clause.value->span : statement.span);
            continue;
        }
        if (clause.pattern->enum_type)
            refresh_type_syntax(*clause.pattern->enum_type);
        const auto info
            = check_enum_pattern(*clause.pattern, *inspected, *enum_type, "switch case");
        if (!info.has_value())
            continue;
        if (!seen.insert(info->variant->name).second) {
            report(current_file_, "duplicate switch case `" + info->variant->name + "`",
                clause.pattern->span);
            continue;
        }
        scopes_.emplace_back();
        if (info->binding.has_value())
            add_local(*info->binding, *info->payload_type);
        check_block(clause.body, false);
        scopes_.pop_back();
    }
    if (!has_default && seen.size() != enum_type->variants.size()) {
        report(current_file_, "switch must cover every enum variant exactly once");
    }
}

std::optional<ConstantExpression> TypeChecker::check_switch_case_value(
    const Expr &expression, const HIRType &switch_type)
{
    const auto type = resolve_alias(switch_type);
    const auto integer = constant_integer_type(type);
    const bool boolean = constant_primitive(type) == bool_type_;
    if (!integer && !boolean) {
        report(current_file_, "value switch requires an integer or bool value", expression.span);
        return std::nullopt;
    }
    const auto checkpoint = diagnostics_.checkpoint();
    auto value = resolve_constant_syntax(expression, current_file_, current_parameters());
    if (diagnostics_.changed_since(checkpoint))
        return std::nullopt;
    if (value)
        *value = TypeSubstitution(type_table_, effect_arguments_).constant(*value);
    if (!value) {
        report(current_file_, "switch case must be a constant expression", expression.span);
        return std::nullopt;
    }
    if (!constant_matches_type(*value, type)) {
        report_type_mismatch(
            current_file_, "switch case", type, constant_type(*value), expression.span);
        return std::nullopt;
    }
    if (value->dependent()) {
        if (integer) {
            if (value->integer_type && !value->integer_type->converts_to(*integer)) {
                report(current_file_, "switch case cannot be converted to the switch type",
                    expression.span);
                return std::nullopt;
            }
            if (!value->integer_type || value->integer_type != integer) {
                value = ConstantExpression::unary(ScalarOperator::None, std::move(*value));
                value->kind = ConstantExpression::Kind::Contextual;
                value->integer_type = integer;
                value->typed = true;
            }
        } else if (boolean && value->category() != ConstantExpression::Category::Boolean) {
            report_type_mismatch(
                current_file_, "switch case", type, constant_type(*value), expression.span);
            return std::nullopt;
        }
        require_constant({ UnaryConstantConstraint(UnaryConstantConstraint::Kind::Defined, *value),
            { expression.span } });
        return value;
    }
    return convert_constant_value(std::move(*value), type, expression.span);
}

class TypeChecker::ExpressionConstraints {
public:
    [[nodiscard]] bool deferred() const { return dependent_tuple_shape_; }

    explicit ExpressionConstraints(
        TypeChecker &checker, std::unordered_map<const Expr *, TypeId> checked = { })
        : checker_(checker)
        , solver_(checker.type_table_, &checker.symbols_.instances)
        , analysis_(checker.type_table_)
        , checked_(std::move(checked))
    {
    }

    std::vector<DiagnosticRecord> solve(const Expr &expression, const HIRType *expected)
    {
        const auto checkpoint = checker_.diagnostics_.checkpoint();
        solver_.default_float
            = from_type(checker_.constant_type(ConstantExpression::float_value(BigFloat { })));
        const auto root = collect(expression);
        if (expected != nullptr)
            solver_.coerce(root, from_type(*expected), origin(expression.span));
        const auto default_integer = from_type(checker_.builtin_type(
            checker_.default_integer_type_, checker_.default_integer_type_->name));
        auto solution = solver_.solve_constraints(solver_.unify(), default_integer, false);
        bool owner_context_applied = owner_defaults_.empty();
        std::unordered_set<const Expr *> expanded_member_accesses;
        std::unordered_set<const Expr *> expanded_pointer_calls;
        std::unordered_map<const Expr *, std::unordered_set<std::size_t>> expanded_method_bounds;
        std::unordered_map<const Expr *, std::unordered_set<std::size_t>> expanded;
        while (true) {
            bool added = false;
            dependent_tuple_shape_ = false;
            for (const auto &[node, base] : indices_) {
                if (expanded_member_accesses.contains(node))
                    continue;
                const auto owner
                    = checker_.resolve_alias(checker_.type_table_.records[solution.resolve(base)]);
                if (owner.kind == HIRType::Kind::Tuple || owner.is_newtype()) {
                    if (const auto element = checker_.positional_element(*node, owner)) {
                        solver_.equate(nodes_.at(node), *element, origin(node->span));
                        added = true;
                    }
                    expanded_member_accesses.insert(node);
                    continue;
                }
                if (owner.kind == HIRType::Kind::Array || owner.kind == HIRType::Kind::Slice) {
                    solver_.equate(nodes_.at(node),
                        std::get<TypeId>(from_argument(owner.arguments.front()).value),
                        origin(node->span));
                    expanded_member_accesses.insert(node);
                    added = true;
                }
            }
            for (const auto &[node, base] : slices_) {
                if (expanded_member_accesses.contains(node))
                    continue;
                auto owner
                    = checker_.resolve_alias(checker_.type_table_.records[solution.resolve(base)]);
                bool read_only = owner.read_only;
                if (owner.kind == HIRType::Kind::Pointer)
                    owner = checker_.resolve_alias(
                        checker_.type_table_.records[owner.arguments.front().type_id()]);
                else if (owner.kind == HIRType::Kind::Array) {
                    const auto access = read_only_location(
                        *node->children.front(), checker_.type_table_,
                        [&](const Expr &value) -> std::optional<TypeId> {
                            const auto found = nodes_.find(&value);
                            return found == nodes_.end()
                                ? std::nullopt
                                : std::optional { solution.resolve(found->second) };
                        },
                        [&](const Expr &value) { return checker_.is_read_only_binding(value); });
                    if (!access)
                        continue;
                    read_only = *access;
                }
                if (owner.kind != HIRType::Kind::Array && owner.kind != HIRType::Kind::Slice)
                    continue;
                solver_.equate(nodes_.at(node),
                    checker_.type_table_.slice_type(owner.arguments.front().type_id(), read_only),
                    origin(node->span));
                expanded_member_accesses.insert(node);
                added = true;
            }
            for (const auto &[field, base] : member_accesses_) {
                if (expanded_member_accesses.contains(field))
                    continue;
                const auto type = to_type(solution.resolve(base));
                if (!type)
                    continue;
                expanded_member_accesses.insert(field);
                auto owner = checker_.resolve_alias(*type);
                while (owner.kind == HIRType::Kind::Pointer) {
                    owner = checker_.resolve_alias(
                        checker_.type_table_.records[owner.arguments.front().type_id()]);
                }
                std::optional<TypeId> member;
                if (owner.kind == HIRType::Kind::Array && field->value == "len") {
                    member = from_type(checker_.builtin_type(
                        checker_.types_.at(SymbolKey { core_module, "usize" }).declaration,
                        "usize"));
                } else if (owner.kind == HIRType::Kind::Slice && owner.arguments.size() == 1) {
                    if (field->value == "len")
                        member = from_type(checker_.builtin_type(
                            checker_.types_.at(SymbolKey { core_module, "usize" }).declaration,
                            "usize"));
                    if (field->value == "ptr")
                        member = pointer(
                            from_type(
                                checker_.type_table_.records[owner.arguments.front().type_id()]),
                            owner.read_only);
                } else if (const auto *structure = checker_.find_structure(owner);
                    structure != nullptr) {
                    const auto found
                        = std::find_if(structure->fields.begin(), structure->fields.end(),
                            [&](const auto &item) { return item.name == field->value; });
                    if (found != structure->fields.end()) {
                        std::unordered_map<SymbolId, GenericArgument> parameters;
                        for (std::size_t index = 0;
                            index < std::min(structure->parameters.size(), owner.arguments.size());
                            ++index)
                            parameters.emplace(checker_.symbols_.parameters.at(structure)[index],
                                from_argument(owner.arguments[index]));
                        member = from_type(checker_.member_type(*structure, found->type),
                            parameters, checker_.type_decl_file(*structure));
                    }
                }
                if (member.has_value()) {
                    solver_.equate(nodes_.at(field), *member, origin(field->span));
                    added = true;
                }
            }
            for (const auto &[node, child] : pointer_operations_) {
                if (expanded_member_accesses.contains(node))
                    continue;
                const auto operand
                    = checker_.type_table_
                          .records[checker_.type_table_.resolve_alias(solution.resolve(child))];
                if (node->syntax_operator == SyntaxOperator::Dereference) {
                    if (operand.kind != HIRType::Kind::Pointer)
                        continue;
                    solver_.equate(
                        nodes_.at(node), operand.arguments.front().type_id(), origin(node->span));
                } else {
                    const auto read_only = read_only_location(
                        *node->children.front(), checker_.type_table_,
                        [&](const Expr &value) -> std::optional<TypeId> {
                            const auto found = nodes_.find(&value);
                            return found == nodes_.end()
                                ? std::nullopt
                                : std::optional { solution.resolve(found->second) };
                        },
                        [&](const Expr &value) { return checker_.is_read_only_binding(value); });
                    if (!read_only)
                        continue;
                    solver_.equate(nodes_.at(node), pointer(solution.resolve(child), *read_only),
                        origin(node->span));
                }
                expanded_member_accesses.insert(node);
                added = true;
            }
            for (const auto &[call, target] : pointer_calls_) {
                if (expanded_pointer_calls.contains(call))
                    continue;
                const auto signature = to_type(solution.resolve(target));
                if (!signature
                    || (signature->kind != HIRType::Kind::CFunction
                        && signature->kind != HIRType::Kind::Function))
                    continue;
                solver_.equate(
                    nodes_.at(call), signature->arguments.front().type_id(), origin(call->span));
                for (std::size_t index = 1;
                    index < call->children.size() && index < signature->arguments.size(); ++index)
                    solver_.coerce(nodes_.at(call->children[index].get()),
                        signature->arguments[index].type_id(), origin(call->children[index]->span));
                expanded_pointer_calls.insert(call);
                added = true;
            }
            // A method result or projection may supply the tuple shape only
            // after the corresponding member constraint has been solved.
            std::erase_if(tuple_calls_, [&](const auto &pending) {
                auto &arguments = calls_.at(pending.call).arguments;
                if (!match_call_parameters(pending.signature, pending.actuals, pending.sources,
                        arguments, 0, pending.file, &solution))
                    return false;
                finish_call(*pending.call, pending.file);
                added = true;
                return true;
            });
            for (auto &[call, method] : methods_) {
                if (expanded_pointer_calls.contains(call))
                    continue;
                if (!method.selection) {
                    HIRType target;
                    if (method.explicit_target) {
                        target = *method.explicit_target;
                    } else {
                        const auto receiver = to_type(solution.resolve(method.base));
                        if (!receiver)
                            continue;
                        target = *receiver;
                    }
                    if (method.type_owned) {
                        method.selection = checker_.type_owned_method(target, method.callee->value);
                        if (!method.selection)
                            continue;
                    } else {
                        const auto candidates = method.receiver_form
                            ? checker_.receiver_methods(target, *method.callee)
                            : checker_.method_candidates(
                                  target, method.callee->value, method.explicit_interface);
                        if (candidates.size() != 1)
                            continue;
                        method.selection = candidates.front();
                    }
                    const auto &signature = method.selection->signature;
                    std::unordered_map<SymbolId, GenericArgument> parameters;
                    std::vector<SymbolId> generic_ids;
                    generic_ids.reserve(signature.generic_parameters.size());
                    for (const auto &parameter : signature.generic_parameters)
                        generic_ids.push_back(parameter.symbol);
                    const auto explicit_arguments
                        = checker_.generic_arguments_of(method.call_syntax->generic_arguments);
                    const auto normalized_explicit = method.call_syntax->generic_arguments.empty()
                        ? std::optional<std::vector<GenericArgument>> { }
                        : checker_.normalize_generic_parameter_arguments(generic_ids,
                              explicit_arguments, checker_.current_file_, method.call_syntax->span,
                              "wrong number of method type arguments");
                    for (std::size_t index = 0; index < signature.generic_parameters.size();
                        ++index) {
                        const auto &parameter = signature.generic_parameters[index];
                        auto argument = normalized_explicit && index < normalized_explicit->size()
                            ? from_argument((*normalized_explicit)[index])
                            : parameter_variable(parameter.symbol);
                        parameters.emplace(parameter.symbol, argument);
                        method.arguments.push_back(std::move(argument));
                    }
                    const auto instantiate
                        = [&](const HIRType &type) { return from_type(type, parameters); };
                    const std::size_t parameter_offset = method.receiver_form ? 1 : 0;
                    if (!match_call_parameters(signature.parameters, method.actuals, method.sources,
                            parameters, parameter_offset, std::nullopt, &solution)) {
                        method.selection.reset();
                        method.arguments.clear();
                        continue;
                    }
                    for (std::size_t index = 0; index < signature.generic_parameters.size();
                        ++index)
                        method.arguments[index]
                            = parameters.at(signature.generic_parameters[index].symbol);
                    solver_.equate(method.result,
                        instantiate(signature.return_type.value_or(unit_type())),
                        origin(call->span));
                    if (method.selection->function.declaration) {
                        const auto &function = *method.selection->function.declaration;
                        const auto &ids = checker_.symbols_.parameters.at(&function);
                        const auto function_generic_offset
                            = checker_.function_parameter_offset(function);
                        std::unordered_map<SymbolId, GenericArgument> function_parameters;
                        for (std::size_t index = 0; index < method.selection->arguments.size();
                            ++index)
                            function_parameters.emplace(
                                ids[index], from_argument(method.selection->arguments[index]));
                        for (std::size_t index = 0; index < method.arguments.size(); ++index)
                            function_parameters.emplace(
                                ids[function_generic_offset + index], method.arguments[index]);
                        bind_constant_arguments(function, *call, function_parameters,
                            method.selection->function.file_index, method.receiver_form ? 1 : 0);
                        apply_function_constraints(function, function_parameters, call->span);
                    }
                    added = true;
                }
                const auto &signature = method.selection->signature;
                for (std::size_t index = 0; index < signature.generic_parameters.size(); ++index) {
                    const auto &parameter = signature.generic_parameters[index];
                    if (expanded_method_bounds[call].contains(index)
                        || parameter.kind != GenericParameter::Kind::Type)
                        continue;
                    std::vector<GenericArgument> elements;
                    if (method.arguments[index].is_pack())
                        elements = method.arguments[index].pack();
                    else
                        elements.emplace_back(method.arguments[index]);
                    for (const auto &element : elements) {
                        const auto *term = std::get_if<TypeId>(&element.value);
                        if (!term)
                            continue;
                        const auto subject = to_type(solution.resolve(*term));
                        if (!subject)
                            continue;
                        std::unordered_map<SymbolId, GenericArgument> parameters;
                        for (std::size_t i = 0; i < signature.generic_parameters.size(); ++i)
                            parameters.emplace(
                                signature.generic_parameters[i].symbol, method.arguments[i]);
                        parameters.insert_or_assign(parameter.symbol, element);
                        const auto &group = signature.constraints.entries().empty()
                            ? checker_.bounds(parameter.symbol)
                            : signature.constraints;
                        for (auto b : group.interfaces()) {
                            if (checker_.type_table_.records[b.subject].parameter
                                != parameter.symbol)
                                continue;
                            const auto requirement = b.interface;
                            const auto bound = to_type(solution.resolve(
                                from_type(checker_.type_table_.records[requirement], parameters)));
                            if (!bound)
                                continue;
                            added |= collect_interface_arguments(
                                *subject, *bound, parameters, origin(call->span));
                        }
                    }
                    expanded_method_bounds[call].insert(index);
                }
            }
            if (added) {
                solution = solver_.solve_constraints(solver_.unify(), default_integer, false);
                continue;
            }
            for (const auto &[call, entry] : calls_) {
                if (!entry.function)
                    continue;
                const auto &ids = checker_.symbols_.parameters.at(entry.function);
                for (std::size_t index = 0; index < ids.size(); ++index) {
                    const auto &parameter = checker_.symbols_.generic_parameters.at(ids[index]);
                    if (parameter.kind != GenericParameter::Kind::Type || parameter.variadic
                        || expanded[call].contains(index))
                        continue;
                    const auto *term = std::get_if<TypeId>(&entry.parameters[index].value);
                    if (term == nullptr)
                        continue;
                    const auto subject = to_type(solution.resolve(*term));
                    if (!subject)
                        continue;
                    expanded[call].insert(index);
                    for (auto requirement : checker_.bounds(parameter.symbol).interfaces())
                        added |= collect_interface_arguments(*subject,
                            checker_.type_table_.records[requirement.interface], entry.arguments,
                            origin(call->span));
                }
            }
            if (!added && !owner_context_applied) {
                // Signature evidence, including literal defaulting, takes precedence over
                // the current owner's binding for otherwise undetermined parameters.
                const auto inferred = solver_.solve_constraints(solution, default_integer);
                for (const auto &entry : owner_defaults_) {
                    if (entry.argument.is_type()) {
                        const auto type = inferred.resolve(entry.argument.type_id());
                        if (checker_.type_table_.records[type].kind != HIRType::Kind::Inference)
                            continue;
                        solver_.equate(type, entry.value.type_id(), origin(entry.span));
                    } else {
                        const auto value = inferred.resolve(entry.argument.constant());
                        if (value.kind != ConstantExpression::Kind::Variable)
                            continue;
                        solver_.constants.equate(value, entry.value.constant(), origin(entry.span));
                    }
                    added = true;
                }
                owner_context_applied = true;
            }
            if (!added)
                break;
            solution = solver_.solve_constraints(solver_.unify(), default_integer, false);
        }
        if (dependent_tuple_shape_) {
            checker_.defer_current_function();
            return { };
        }
        solution = solver_.solve_constraints(std::move(solution), default_integer);
        for (const auto &obligation : type_queries(solution.constraints)) {
            if (obligation.any_type_operand([&](TypeId id) { return !to_type(id); }))
                continue;
            for (const auto &span : obligation.origins)
                checker_.record_type_constraint(obligation, span);
        }
        for (const auto &equation : solution.constants.unresolved) {
            const auto left = solution.resolve(equation.left);
            const auto right = solution.resolve(equation.right);
            if (!has_inference_variable(left) && !has_inference_variable(right))
                checker_.require_constant(
                    { BinaryConstantConstraint(BinaryConstantConstraint::Kind::Equal, left, right),
                        solver_.origins.at(equation.origin) });
        }
        for (auto constraint : constant_queries(constant_requirements_)) {
            const auto checkpoint = checker_.diagnostics_.checkpoint();
            bool pending = false;
            constraint.transform([&](TypeId t) { return solution.resolve(t); },
                [&](const auto &value) {
                    auto result = solution.resolve(value);
                    pending |= has_inference_variable(result);
                    return result;
                });
            if (checker_.diagnostics_.changed_since(checkpoint)) {
                DiagnosticRecord note(constraint.origins.front().file_index,
                    constraint.origins.front(), "while checking this function call");
                note.severity = DiagnosticSeverity::Note;
                checker_.diagnostics_.push_back(std::move(note));
                continue;
            }
            if (!pending)
                checker_.require_constant(std::move(constraint));
        }
        for (const auto &[node, term] : nodes_) {
            if (const auto *type = to_type(solution.resolve(term)))
                checker_.solved_expression_types_.insert_or_assign(node, type->id);
        }
        for (const auto &[call, entry] : calls_) {
            std::vector<GenericArgument> arguments;
            for (const auto &parameter : entry.parameters) {
                if (parameter.is_pack()) {
                    std::vector<GenericArgument> elements;
                    for (const auto &element : parameter.pack()) {
                        if (element.is_type()) {
                            const auto type = to_type(solution.resolve(element.type_id()));
                            if (!type)
                                break;
                            elements.emplace_back(type->id);
                        } else
                            elements.emplace_back(solution.resolve(element.constant()));
                    }
                    if (elements.size() != parameter.pack().size())
                        break;
                    arguments.emplace_back(std::move(elements));
                } else if (const auto *term = std::get_if<TypeId>(&parameter.value)) {
                    const auto type = to_type(solution.resolve(*term));
                    if (!type)
                        break;
                    arguments.emplace_back(type->id);
                } else {
                    auto value = solution.resolve(parameter.constant());
                    if (has_inference_variable(value))
                        break;
                    arguments.emplace_back(std::move(value));
                }
            }
            if (arguments.size() == entry.parameters.size()) {
                if (entry.function != nullptr && checker_.current_function_ != nullptr
                    && !checker_.symbols_.parameters.at(checker_.current_function_).empty()
                    && !checker_.symbols_.parameters.at(entry.function).empty())
                    checker_.record_generic_call_edge(
                        *checker_.current_function_, *entry.function, arguments, call->span);
                checker_.solved_call_arguments_.insert_or_assign(call, std::move(arguments));
            }
        }
        for (const auto &[call, method] : methods_) {
            if (!method.selection
                || method.arguments.size() != method.selection->signature.generic_parameters.size())
                continue;
            std::vector<GenericArgument> arguments;
            for (const auto &argument : method.arguments) {
                if (argument.is_pack()) {
                    std::vector<GenericArgument> elements;
                    for (const auto &element : argument.pack()) {
                        const auto type = to_type(solution.resolve(element.type_id()));
                        if (!type)
                            break;
                        elements.emplace_back(type->id);
                    }
                    if (elements.size() != argument.pack().size())
                        break;
                    arguments.emplace_back(std::move(elements));
                    continue;
                }
                if (const auto *term = std::get_if<TypeId>(&argument.value)) {
                    const auto type = to_type(solution.resolve(*term));
                    if (!type)
                        break;
                    arguments.emplace_back(type->id);
                } else {
                    auto value = solution.resolve(argument.constant());
                    if (has_inference_variable(value))
                        break;
                    arguments.emplace_back(std::move(value));
                }
            }
            if (arguments.size() == method.arguments.size())
                checker_.solved_method_arguments_.insert_or_assign(call, std::move(arguments));

            if (method.type_owned && !method.selection->arguments.empty()) {
                std::vector<GenericArgument> owner_arguments;
                owner_arguments.reserve(method.selection->arguments.size());
                bool resolved = true;
                for (const auto &argument : method.selection->arguments) {
                    if (const auto *term = std::get_if<TypeId>(&argument.value)) {
                        const auto type = to_type(solution.resolve(*term));
                        if (!type) {
                            resolved = false;
                            owner_arguments.emplace_back(solution.resolve(*term));
                            continue;
                        }
                        owner_arguments.emplace_back(type->id);
                    } else {
                        auto value = solution.resolve(argument.constant());
                        if (has_inference_variable(value))
                            resolved = false;
                        owner_arguments.emplace_back(std::move(value));
                    }
                }
                if (resolved) {
                    checker_.solved_method_owner_arguments_.insert_or_assign(
                        call, std::move(owner_arguments));
                } else if (solution.errors.empty()) {
                    const auto *owner = checker_.declaration_for(*method.explicit_target);
                    std::string missing;
                    for (std::size_t index = 0; index < owner_arguments.size(); ++index) {
                        const auto &argument = owner_arguments[index];
                        const bool undetermined = argument.is_type()
                            ? !to_type(argument.type_id())
                            : has_inference_variable(argument.constant());
                        if (!undetermined)
                            continue;
                        if (!missing.empty())
                            missing += ", ";
                        missing += "`" + owner->parameters[index] + "`";
                    }
                    checker_.report(checker_.current_file_,
                        "cannot infer owner generic arguments for `" + owner->name
                            + "`: undetermined parameters " + missing,
                        method.callee->children.front()->span);
                }
            }
        }
        std::vector<DiagnosticRecord> errors;
        for (const auto &error : solution.errors) {
            const auto &origins = error.origins;
            const auto span = origins.front();
            const std::vector<SourceSpan> related(origins.begin() + 1, origins.end());
            if (error.kind == TypeConstraintError::Kind::NoCommonType) {
                const auto type = to_type(*error.subject);
                checker_.report(
                    span.file_index, checker_.type_table_.common_type_error(type->id), span);
                checker_.diagnostics_.back().related_origins = related;
                return { };
            }
            const auto display
                = [&](TypeId type) { return checker_.type_table_.display(solution.resolve(type)); };
            std::string message = error.kind == TypeConstraintError::Kind::Conflict
                ? std::format("conflicting type requirements: `{}` and `{}` must be the same type",
                      display(*error.subject), display(*error.other))
                : error.kind == TypeConstraintError::Kind::NotConvertible
                ? std::format("cannot implicitly convert `{}` to `{}`", display(*error.subject),
                      display(*error.other))
                : error.kind == TypeConstraintError::Kind::ConstantConflict
                ? "conflicting constant requirements for array lengths or generic arguments"
                : error.kind == TypeConstraintError::Kind::NonInteger
                ? std::format(
                      "expression requires an integer type, got `{}`", display(*error.subject))
                : error.kind == TypeConstraintError::Kind::NonNumeric
                ? std::format(
                      "expression requires a numeric type, got `{}`", display(*error.subject))
                : error.kind == TypeConstraintError::Kind::NonFloating
                ? std::format("expression requires a floating-point type, got `{}`",
                      display(*error.subject))
                : error.kind == TypeConstraintError::Kind::NonEqualityComparable
                ? std::format("equality requires an equality-comparable type, got `{}`",
                      display(*error.subject))
                : error.kind == TypeConstraintError::Kind::NonPointer
                ? std::format(
                      "expression requires a pointer type, got `{}`", display(*error.subject))
                : error.kind == TypeConstraintError::Kind::Incomplete
                ? "pointer arithmetic requires a complete pointee type"
                : error.kind == TypeConstraintError::Kind::NonNilCompatible
                ? std::format(
                      "`nil` requires a pointer or slice type, got `{}`", display(*error.subject))
                : error.kind == TypeConstraintError::Kind::UndeterminedNilCompatible
                ? "`nil` requires an expected pointer or slice type"
                : "pointer type cannot be inferred";
            errors.emplace_back(span.file_index, span, std::move(message), related);
        }
        if (errors.empty() && !checker_.diagnostics_.changed_since(checkpoint)) {
            for (const auto &[expression, declaration] : enum_constructors_) {
                const auto type = solution.resolve(nodes_.at(expression));
                const auto arguments = checker_.type_table_.records[type].arguments;
                std::string missing;
                for (std::size_t i = 0; i < arguments.size(); ++i) {
                    const auto &argument = arguments[i];
                    const bool unresolved = argument.is_type()
                        ? !to_type(argument.type_id())
                        : has_inference_variable(argument.constant());
                    if (!unresolved)
                        continue;
                    if (!missing.empty())
                        missing += ", ";
                    missing += "`" + declaration->parameters[i] + "`";
                }
                if (!missing.empty())
                    checker_.report(checker_.current_file_,
                        "cannot infer generic arguments for enum `" + declaration->name
                            + "`: undetermined parameters " + missing
                            + "; provide explicit generic arguments or an expected enum type",
                        expression->span);
            }
        }
        return errors;
    }

private:
    std::size_t origin(SourceSpan span)
    {
        span.file_index = checker_.current_file_;
        return inherited_origin({ span });
    }

    std::size_t inherited_origin(const std::vector<SourceSpan> &spans)
    {
        const auto found = std::ranges::find_if(solver_.origins, [&](const auto &existing) {
            return std::ranges::equal(
                existing, spans, [](const SourceSpan &a, const SourceSpan &b) {
                    return a.file_index == b.file_index && a.begin_offset == b.begin_offset
                        && a.end_offset == b.end_offset;
                });
        });
        if (found != solver_.origins.end())
            return static_cast<std::size_t>(found - solver_.origins.begin());
        solver_.origins.push_back(spans);
        return solver_.origins.size() - 1;
    }

    TypeId symbol_id(const HIRType &type)
    {
        auto canonical = type;
        checker_.normalize_type_identity(canonical);
        canonical.arguments.clear();
        return checker_.type_table_.intern(canonical);
    }

    TypeId constructed(HIRType::Kind kind, std::vector<GenericArgument> arguments = { },
        std::optional<ConstantExpression> length = std::nullopt)
    {
        HIRType type;
        type.kind = kind;
        type.arguments = std::move(arguments);
        type.array_length = std::move(length);
        return checker_.type_table_.intern(type);
    }

    TypeId pointer(TypeId element, bool read_only = false)
    {
        return checker_.type_table_.pointer_type(element, read_only);
    }

    TypeId array(TypeId element, ConstantExpression length)
    {
        return constructed(
            HIRType::Kind::Array, { GenericArgument { element } }, std::move(length));
    }

    TypeId instance(TypeId base, std::vector<GenericArgument> arguments)
    {
        auto type = checker_.type_table_.records[base];
        type.arguments = std::move(arguments);
        return checker_.type_table_.intern(type);
    }

    [[nodiscard]] bool has_inference_variable(const ConstantExpression &value)
    {
        return value.kind == ConstantExpression::Kind::Variable
            || (value.type_operand && analysis_.inspect(*value.type_operand).inference)
            || (value.left && has_inference_variable(*value.left))
            || (value.right && has_inference_variable(*value.right))
            || std::ranges::any_of(value.elements,
                [&](const auto &element) { return has_inference_variable(*element); });
    }

    static ConstantBindings constant_bindings(
        const std::unordered_map<SymbolId, GenericArgument> &parameters)
    {
        ConstantBindings bindings;
        for (const auto &[id, argument] : parameters)
            if (const auto *constant = std::get_if<ConstantExpression>(&argument.value))
                bindings.emplace(id, *constant);
        return bindings;
    }

    GenericArgument parameter_variable(SymbolId parameter)
    {
        if (checker_.symbols_.generic_parameters.at(parameter).kind
            == GenericParameter::Kind::Type) {
            const auto variable = solver_.variable();
            solver_.argument_variables.insert(variable);
            return GenericArgument { variable };
        }
        return GenericArgument { solver_.constants.variable() };
    }

    GenericArgument supplied_argument(SymbolId parameter, const GenericArgumentSyntax &syntax)
    {
        const auto &argument = checker_.checked_generic_arguments_.at(&syntax);
        const auto kind = checker_.symbols_.generic_parameters.at(parameter).kind;
        if ((kind == GenericParameter::Kind::Type) != argument.is_type()) {
            checker_.report(checker_.current_file_,
                "generic argument kind does not match its parameter", syntax.span);
            return parameter_variable(parameter);
        }
        return from_argument(argument);
    }

    GenericArgument from_argument(const GenericArgument &argument,
        const std::unordered_map<SymbolId, GenericArgument> &parameters = { },
        std::optional<std::size_t> definition_file = std::nullopt)
    {
        if (argument.is_pack()) {
            std::vector<GenericArgument> elements;
            for (const auto &element : argument.pack())
                elements.emplace_back(from_argument(element, parameters, definition_file));
            return GenericArgument { std::move(elements) };
        }
        if (argument.is_type())
            return GenericArgument { from_type(
                checker_.type_table_.records[argument.type_id()], parameters, definition_file) };
        return GenericArgument { substitute_constant(
            argument.constant(), constant_bindings(parameters)) };
    }

    void bind_constant_arguments(const FuncDecl &function, const Expr &call,
        const std::unordered_map<SymbolId, GenericArgument> &parameters, std::size_t file,
        std::size_t offset = 0)
    {
        for (std::size_t index = offset;
            index < function.parameters.size() && index - offset + 1 < call.children.size();
            ++index) {
            const auto &parameter = function.parameters[index];
            const auto symbol = checker_.symbols_.constant_parameters.find(&parameter);
            if (symbol == checker_.symbols_.constant_parameters.end())
                continue;
            const auto &argument = *call.children[index - offset + 1];
            auto value = checker_.expression_constant(argument);
            if (!value) {
                checker_.report(checker_.current_file_,
                    std::format("argument for const parameter `{}` must be a constant expression",
                        parameter.name),
                    argument.span);
                continue;
            }
            const auto target
                = from_type(checker_.signature_type(parameter.type), parameters, file);
            *value = checker_.contextualize_constant(
                std::move(*value), checker_.type_table_.records[target]);
            if (const auto integer
                = checker_.constant_integer_type(checker_.type_table_.records[target]);
                integer && value->integer_type != integer) {
                *value = ConstantExpression::unary(ScalarOperator::None, std::move(*value));
                value->kind = ConstantExpression::Kind::Contextual;
                value->integer_type = integer;
            }
            solver_.constants.equate(
                parameters.at(symbol->second).constant(), *value, origin(argument.span));
        }
    }

    TypeId from_type(const HIRType &type,
        const std::unordered_map<SymbolId, GenericArgument> &parameters = { },
        std::optional<std::size_t> definition_file = std::nullopt)
    {
        // Inference nodes have identity. Interning their copied record creates a new unknown.
        if (type.kind == HIRType::Kind::Inference)
            return type.id;
        const auto id = !definition_file && checker_.current_function_
                && checker_.current_function_->owner_target()
            ? checker_.resolved_type_id(checker_.bind_self(
                  type, checker_.type_of(*checker_.current_function_->owner_target())))
            : checker_.resolved_type_id(type);
        GenericBindings bindings;
        for (const auto &[parameter, argument] : parameters)
            bindings.bind(parameter, argument);
        return TypeSubstitution(checker_.type_table_, std::move(bindings)).apply(id);
    }

    [[nodiscard]] const HIRType *to_type(TypeId id)
    {
        if (analysis_.inspect(id).inference)
            return nullptr;
        return &checker_.type_table_.records[id];
    }

    TypeId collect(const Expr &expression)
    {
        if (const auto found = nodes_.find(&expression); found != nodes_.end())
            return found->second;
        const auto result = solver_.variable();
        nodes_.emplace(&expression, result);
        const auto equal
            = [&](TypeId term) { solver_.equate(result, term, origin(expression.span)); };
        if (const auto checked = checked_.find(&expression); checked != checked_.end()) {
            equal(checked->second);
            return result;
        }
        const auto &reference = expression.kind == Expr::Kind::Call && !expression.children.empty()
            ? *expression.children.front()
            : expression;
        if (!checker_.check_member_reference(reference, checker_.current_file_))
            return result;
        const auto checkpoint = checker_.diagnostics_.checkpoint();
        if (const auto constant = checker_.expression_constant(expression)) {
            if (!constant->is_typed()
                && constant->category() == ConstantExpression::Category::String)
                solver_.conversion_sources.emplace(result, checker_.byte_slice_type_);
            if (!constant->is_typed()
                && (constant->category() == ConstantExpression::Category::Integer
                    || constant->category() == ConstantExpression::Category::Floating))
                solver_.require_numeric(result, origin(expression.span),
                    constant->category() == ConstantExpression::Category::Floating);
            else
                equal(from_type(checker_.constant_type(*constant)));
            return result;
        }
        if (expression.kind == Expr::Kind::Bracket
            && checker_.diagnostics_.changed_since(checkpoint))
            return result;
        if (expression.kind == Expr::Kind::Call && !expression.children.empty()) {
            const auto &base = *expression.children.front();
            if (!(base.kind == Expr::Kind::Name && checker_.is_local_name(base.value)))
                if (const auto *binding = checker_.lookup_variable(base, checker_.current_file_);
                    binding && !binding->declaration->generic_parameters.empty())
                    return result;
        }
        switch (expression.kind) {
        case Expr::Kind::Floating:
            solver_.require_numeric(result, origin(expression.span), true);
            break;
        case Expr::Kind::Integer:
            solver_.require_numeric(result, origin(expression.span));
            break;
        case Expr::Kind::Null:
            solver_.require_nil_compatible(result, origin(expression.span));
            break;
        case Expr::Kind::Block:
            equal(from_type(unit_type()));
            break;
        case Expr::Kind::String:
            if (expression.c_string) {
                const auto byte_type = checker_.type_table_.intern(checker_.builtin_type(
                    checker_.types_.at(SymbolKey { core_module, "__c_char" }).declaration,
                    "__c_char"));
                equal(from_type(checker_.type_table_
                        .records[checker_.type_table_.pointer_type(byte_type, true)]));
            } else {
                equal(from_type(checker_.type_table_.records[checker_.byte_slice_type_]));
            }
            break;
        case Expr::Kind::Boolean:
            equal(from_type(checker_.builtin_type(checker_.bool_type_, checker_.bool_type_->name)));
            break;
        case Expr::Kind::TypeConstructor:
            if (expression.type_expression.has_value())
                equal(from_type(checker_.type_of(*expression.type_expression)));
            break;
        case Expr::Kind::TupleLiteral: {
            std::vector<GenericArgument> components;
            for (const auto &child : expression.children) {
                const auto component = solver_.variable();
                components.emplace_back(component);
                solver_.coerce(collect(*child), component, origin(child->span));
            }
            equal(constructed(HIRType::Kind::Tuple, std::move(components)));
            break;
        }
        case Expr::Kind::ArrayLiteral: {
            const auto &syntax = *expression.type_expression;
            const auto element = from_type(checker_.type_of(*syntax.element));
            const auto length = ConstantExpression::integer_value(
                BigInt(static_cast<std::int64_t>(expression.children.size())));
            equal(array(element, length));
            for (const auto &child : expression.children)
                solver_.coerce(collect(*child), element, origin(child->span));
            break;
        }
        case Expr::Kind::Name:
            if (const auto *global = checker_.lookup_global(expression)) {
                if (auto type = checker_.check_global(*global))
                    equal(from_type(*type));
                break;
            }
            if (!checker_.is_local_name(expression.value)) {
                const auto *function
                    = checker_.lookup_function(expression.value, checker_.current_file_);
                if (function
                    && (function->declaration->external_c_abi
                        || function->declaration->export_symbol)) {
                    equal(from_type(checker_.c_function_type(*function->declaration)));
                    break;
                }
                if (function && function->file_index == checker_.current_file_)
                    if (const auto signature = checker_.function_type(*function->declaration)) {
                        equal(from_type(*signature));
                        break;
                    }
            }
            if (checker_.current_file_ < checker_.imported_symbols_.size()) {
                const auto found
                    = checker_.imported_symbols_[checker_.current_file_].find(expression.value);
                const auto *imported
                    = found == checker_.imported_symbols_[checker_.current_file_].end()
                    ? nullptr
                    : std::get_if<ImportedVariant>(&found->second.target);
                if (imported != nullptr && !imported->variant->payload.has_value()) {
                    enum_constructors_.emplace_back(&expression, imported->enum_declaration);
                    std::vector<GenericArgument> arguments;
                    const auto &parameters
                        = checker_.symbols_.parameters.at(imported->enum_declaration);
                    arguments.reserve(parameters.size());
                    for (std::size_t index = 0; index < parameters.size(); ++index) {
                        arguments.push_back(index < expression.generic_arguments.size()
                                ? supplied_argument(
                                      parameters[index], expression.generic_arguments[index])
                                : parameter_variable(parameters[index]));
                    }
                    equal(instance(symbol_id(checker_.builtin_type(imported->enum_declaration,
                                       imported->enum_declaration->name)),
                        std::move(arguments)));
                    break;
                }
            }
            if (!checker_.is_local_name(expression.value) && checker_.current_function_) {
                const auto &scope = checker_.symbols_.scopes.at(checker_.current_function_);
                if (const auto found = scope.find(expression.value); found != scope.end()) {
                    const auto parameter = checker_.symbols_.generic_parameters.find(found->second);
                    if (parameter != checker_.symbols_.generic_parameters.end()
                        && parameter->second.kind != GenericParameter::Kind::Type)
                        equal(from_type(*checker_.infer_name(expression.value)));
                }
            }
            for (auto scope = checker_.scopes_.rbegin(); scope != checker_.scopes_.rend();
                ++scope) {
                if (const auto found = scope->find(expression.value); found != scope->end()) {
                    if (found->second.state == SemanticState::Poisoned)
                        break;
                    if (found->second.pack)
                        checker_.report(checker_.current_file_, "parameter pack requires expansion",
                            expression.span);
                    equal(from_type(found->second.constant
                            ? checker_.constant_type(*found->second.constant)
                            : checker_.type_table_.records[*found->second.type]));
                    break;
                }
            }
            break;
        case Expr::Kind::Unary: {
            const auto kind
                = scalar_operator_kind(resolve_scalar_operator(expression.syntax_operator));
            const auto child = collect(*expression.children.front());
            if (kind == ScalarOperatorKind::UnaryInteger) {
                equal(child);
                if (expression.syntax_operator == SyntaxOperator::Negate)
                    solver_.require_numeric(result, origin(expression.span));
                else
                    solver_.require_integer(result, origin(expression.span));
            } else if (kind == ScalarOperatorKind::UnaryLogical) {
                const auto boolean = from_type(
                    checker_.builtin_type(checker_.bool_type_, checker_.bool_type_->name));
                equal(boolean);
                solver_.equate(child, boolean, origin(expression.span));
            } else if (expression.syntax_operator == SyntaxOperator::AddressOf) {
                pointer_operations_.emplace(&expression, child);
            } else if (expression.syntax_operator == SyntaxOperator::Dereference) {
                pointer_operations_.emplace(&expression, child);
                solver_.require_pointer(child, origin(expression.span));
            }
            break;
        }
        case Expr::Kind::Binary: {
            const auto kind
                = scalar_operator_kind(resolve_scalar_operator(expression.syntax_operator));
            const auto left = collect(*expression.children[0]);
            const auto right = collect(*expression.children[1]);
            if (kind == ScalarOperatorKind::Logical) {
                const auto boolean = from_type(
                    checker_.builtin_type(checker_.bool_type_, checker_.bool_type_->name));
                equal(boolean);
                solver_.equate(left, boolean, origin(expression.span));
                solver_.equate(right, boolean, origin(expression.span));
            } else if (kind == ScalarOperatorKind::Equality
                || kind == ScalarOperatorKind::Ordering) {
                equal(from_type(
                    checker_.builtin_type(checker_.bool_type_, checker_.bool_type_->name)));
                if (kind == ScalarOperatorKind::Equality) {
                    if ((expression.children[0]->kind == Expr::Kind::Null)
                        != (expression.children[1]->kind == Expr::Kind::Null))
                        solver_.equate(left, right, origin(expression.span));
                    solver_.require_equality_comparable(left, right, origin(expression.span));
                } else {
                    const auto common
                        = type_term(TypeNormalizer(checker_.type_table_).common(left, right));
                    solver_.require_numeric(common, origin(expression.span));
                    solver_.equate(solver_.variable(), common, origin(expression.span));
                }
            } else if (kind == ScalarOperatorKind::Shift) {
                equal(left);
                solver_.require_integer(left, origin(expression.span));
                solver_.require_integer(right, origin(expression.span));
            } else if (expression.syntax_operator == SyntaxOperator::Add
                || expression.syntax_operator == SyntaxOperator::Subtract) {
                solver_.additive(result, left, right, origin(expression.span));
            } else {
                equal(type_term(TypeNormalizer(checker_.type_table_).common(left, right)));
                solver_.require_numeric(result, origin(expression.span));
            }
            break;
        }
        case Expr::Kind::TypePredicate:
            equal(from_type(checker_.builtin_type(checker_.bool_type_, checker_.bool_type_->name)));
            break;
        case Expr::Kind::Slice: {
            const auto &source = *expression.children.front();
            const auto base = collect(source);
            const auto constant = checker_.expression_constant(source);
            if (constant && !constant->is_typed()
                && constant->category() == ConstantExpression::Category::String) {
                solver_.coerce(base, checker_.byte_slice_type_, origin(source.span));
                equal(checker_.byte_slice_type_);
            } else {
                slices_.emplace(&expression, base);
            }
            for (std::size_t i = 1; i < expression.children.size(); ++i)
                collect(*expression.children[i]);
            break;
        }
        case Expr::Kind::Bracket: {
            const auto base = collect(*expression.children.front());
            if (expression.generic_arguments.size() == 1
                && expression.generic_arguments.front().expression)
                solver_.require_integer(collect(*expression.generic_arguments.front().expression),
                    origin(expression.span));
            indices_.emplace(&expression, base);
            break;
        }
        case Expr::Kind::Handle:
            if (expression.handler)
                collect(*expression.handler);
            if (!expression.children.empty())
                equal(collect(*expression.children.front()));
            break;
        case Expr::Kind::Catch:
            if (!expression.children.empty())
                equal(collect(*expression.children.front()));
            for (const auto &clause : expression.catch_clauses) {
                if (clause && clause->value) {
                    solver_.equate(result, collect(*clause->value), origin(clause->span));
                } else if (clause && clause->body
                    && checker_.block_can_fall_through(*clause->body, checker_.facts_)) {
                    const auto &body = *clause->body;
                    if (!body.empty() && body.back()->kind == Stmt::Kind::Expression) {
                        solver_.equate(
                            result, collect(*body.back()->expression), origin(clause->span));
                    }
                    // An implicit unit result is checked after the body has been typed. The
                    // constraint pass cannot reliably determine whether control reaches it.
                }
            }
            break;
        case Expr::Kind::Resume:
            if (checker_.handler_result_type_.has_value())
                equal(from_type(*checker_.handler_result_type_));
            for (const auto &child : expression.children)
                collect(*child);
            break;
        case Expr::Kind::FunctionLiteral:
            break;
        case Expr::Kind::StructLiteral: {
            const auto self_owner = !expression.qualifier && expression.value == self_type_name
                    && checker_.current_function_ && checker_.current_function_->owner_target()
                ? std::optional<HIRType> { checker_.resolve_alias(
                      checker_.type_of(*checker_.current_function_->owner_target())) }
                : std::nullopt;
            const auto *reference = self_owner
                ? checker_.type_ref(*self_owner)
                : checker_.lookup_type(expression, checker_.current_file_);
            if (!reference)
                break;
            const auto &declaration = *reference->declaration;
            std::unordered_map<SymbolId, GenericArgument> parameters;
            std::vector<GenericArgument> arguments;
            for (std::size_t index = 0; index < declaration.parameters.size(); ++index) {
                const auto id = checker_.symbols_.parameters.at(&declaration)[index];
                auto argument = self_owner ? from_argument(self_owner->arguments[index])
                    : index < expression.generic_arguments.size()
                    ? supplied_argument(id, expression.generic_arguments[index])
                    : parameter_variable(id);
                parameters.emplace(id, argument);
                arguments.push_back(std::move(argument));
            }
            equal(instance(symbol_id(checker_.builtin_type(&declaration, declaration.name)),
                std::move(arguments)));
            const auto &representation = checker_.representation_decl(declaration);
            const auto &fields = representation.fields;
            for (std::size_t index = 0; index < expression.children.size(); ++index) {
                const auto child = collect(*expression.children[index]);
                if (index >= expression.names.size())
                    continue;
                const auto field = std::find_if(fields.begin(), fields.end(),
                    [&](const auto &item) { return item.name == expression.names[index]; });
                if (field != fields.end())
                    solver_.coerce(child,
                        from_type(checker_.member_type(representation, field->type), parameters,
                            checker_.type_decl_file(declaration)),
                        origin(expression.span));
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

    void collect_selector(const Expr &expression, const TypeId &result)
    {
        if (const auto *global = checker_.lookup_global(expression)) {
            if (auto type = checker_.check_global(*global))
                solver_.equate(result, from_type(*type), origin(expression.span));
            return;
        }
        if (expression.children.empty())
            return;
        const auto &base_syntax = *expression.children.front();
        const auto &resolved = checker_.resolve_selector(expression, checker_.current_file_);
        if (const auto *function = resolved.module_member.get<FunctionRef>(); function
            && (function->declaration->external_c_abi || function->declaration->export_symbol)) {
            solver_.equate(result, from_type(checker_.c_function_type(*function->declaration)),
                origin(expression.span));
            return;
        }
        if (const auto *function = resolved.module_member.get<FunctionRef>(); function) {
            if (const auto type = checker_.function_type(*function->declaration))
                solver_.equate(result, from_type(*type), origin(expression.span));
            return;
        }
        if (resolved.enum_type && resolved.variant) {
            collect_variant(expression, resolved, base_syntax.generic_arguments, { }, result);
            return;
        }
        if (resolved.module_member.state != ModuleMemberResolution::State::NotModule)
            return;
        member_accesses_.emplace(&expression, collect(base_syntax));
    }

    void collect_variant(const Expr &expression, const SelectorResolution &resolved,
        const std::vector<GenericArgumentSyntax> &arguments, const std::vector<TypeId> &actuals,
        TypeId result)
    {
        HIRType type;
        if (resolved.self_enum) {
            type = checker_.type_table_.records[*resolved.self_enum];
        } else {
            const auto &declaration = *resolved.owner_type->declaration;
            auto owner = checker_.builtin_type(&declaration, declaration.name);
            for (const auto id : checker_.symbols_.parameters.at(&declaration)) {
                const auto index = owner.arguments.size();
                owner.arguments.push_back(index < arguments.size()
                        ? supplied_argument(id, arguments[index])
                        : parameter_variable(id));
            }
            type = checker_.resolve_alias(owner);
        }
        if (resolved.variant->payload && actuals.size() == 1) {
            std::unordered_map<SymbolId, GenericArgument> parameters;
            const auto &ids = checker_.symbols_.parameters.at(resolved.enum_type);
            for (std::size_t index = 0; index < ids.size(); ++index)
                parameters.emplace(ids[index], type.arguments[index]);
            solver_.coerce(actuals.front(),
                from_type(checker_.member_type(*resolved.enum_type, *resolved.variant->payload),
                    parameters, checker_.type_decl_file(*resolved.enum_type)),
                origin(expression.span));
        }
        solver_.equate(result, from_type(type), origin(expression.span));
        enum_constructors_.emplace_back(&expression, resolved.enum_type);
    }

    void collect_call(const Expr &expression, const TypeId &result)
    {
        if (expression.children.empty())
            return;
        const auto &callee_syntax = *expression.children.front();
        const auto &callee = callee_syntax.reference();
        if (callee.kind == Expr::Kind::Name && callee.value == "compile_error") {
            solver_.equate(result, from_type(never_type()), origin(expression.span));
            return;
        }
        if (callee.kind == Expr::Kind::Name
            && (callee.value == "sizeof" || callee.value == "alignof")) {
            solver_.equate(result,
                from_type(checker_.builtin_type(
                    checker_.types_.at(SymbolKey { core_module, "usize" }).declaration, "usize")),
                origin(expression.span));
            return;
        }
        std::vector<const Expr *> source_arguments;
        source_arguments.reserve(expression.children.size() - 1);
        for (std::size_t index = 1; index < expression.children.size(); ++index)
            source_arguments.push_back(expression.children[index].get());
        const auto components = checker_.expand_call_arguments(expression, source_arguments);
        std::vector<TypeId> actuals;
        std::vector<const Expr *> actual_sources;
        actuals.reserve(components.size());
        actual_sources.reserve(components.size());
        for (const auto &component : components) {
            actual_sources.push_back(component.expression);
            if (!component.tuple_index) {
                actuals.push_back(collect(*component.expression));
            } else if (component.expression->kind == Expr::Kind::TupleLiteral
                && *component.tuple_index < component.expression->children.size()) {
                actuals.push_back(collect(*component.expression->children[*component.tuple_index]));
            } else if (component.type) {
                actuals.push_back(from_type(*component.type));
            }
        }
        if (checker_.lookup_global(callee)) {
            pointer_calls_.emplace(&expression, collect(callee_syntax));
            return;
        }
        if (callee.kind == Expr::Kind::Name && checker_.is_local_name(callee.value)) {
            const auto inferred = checker_.infer_name(callee.value);
            if (!inferred)
                return;
            const auto type = checker_.resolve_alias(*inferred);
            if (callee_syntax.kind == Expr::Kind::Bracket
                && (type.kind == HIRType::Kind::Array || type.kind == HIRType::Kind::Slice)) {
                pointer_calls_.emplace(&expression, collect(callee_syntax));
                return;
            }
            if (type.kind == HIRType::Kind::CFunction || type.kind == HIRType::Kind::Function) {
                solver_.equate(result,
                    from_type(checker_.type_table_.records[type.arguments[0].type_id()]),
                    origin(expression.span));
                for (std::size_t index = 0;
                    index < actuals.size() && index + 1 < type.arguments.size(); ++index)
                    solver_.coerce(actuals[index],
                        from_type(
                            checker_.type_table_.records[type.arguments[index + 1].type_id()]),
                        origin(actual_sources[index]->span));
                return;
            }
        }
        if (callee.kind == Expr::Kind::Name && !checker_.effect_member(callee.value)
            && checker_.current_file_ < checker_.imported_symbols_.size()) {
            const auto found
                = checker_.imported_symbols_[checker_.current_file_].find(callee.value);
            const auto *imported = found == checker_.imported_symbols_[checker_.current_file_].end()
                ? nullptr
                : std::get_if<ImportedVariant>(&found->second.target);
            if (imported != nullptr) {
                const auto &declaration = *imported->enum_declaration;
                enum_constructors_.emplace_back(&expression, &declaration);
                std::unordered_map<SymbolId, GenericArgument> parameters;
                std::vector<GenericArgument> arguments;
                for (std::size_t index = 0; index < declaration.parameters.size(); ++index) {
                    const auto parameter = checker_.symbols_.parameters.at(&declaration)[index];
                    auto term = index < callee_syntax.generic_arguments.size()
                        ? supplied_argument(parameter, callee_syntax.generic_arguments[index])
                        : parameter_variable(parameter);
                    parameters.emplace(parameter, term);
                    arguments.push_back(std::move(term));
                }
                if (imported->variant->payload.has_value() && actuals.size() == 1)
                    solver_.coerce(actuals.front(),
                        from_type(checker_.member_type(declaration, *imported->variant->payload),
                            parameters, checker_.type_decl_file(declaration)),
                        origin(expression.span));
                solver_.equate(result,
                    instance(symbol_id(checker_.builtin_type(&declaration, declaration.name)),
                        std::move(arguments)),
                    origin(expression.span));
                return;
            }
            const auto *operation
                = found == checker_.imported_symbols_[checker_.current_file_].end()
                ? nullptr
                : std::get_if<ImportedEffectOperation>(&found->second.target);
            if (operation != nullptr) {
                const auto &declaration = *operation->effect.declaration;
                std::unordered_map<SymbolId, GenericArgument> parameters;
                std::vector<GenericArgument> arguments;
                const auto &ids = checker_.symbols_.parameters.at(&declaration);
                for (std::size_t index = 0; index < ids.size(); ++index) {
                    auto argument = index < callee_syntax.generic_arguments.size()
                        ? supplied_argument(ids[index], callee_syntax.generic_arguments[index])
                        : parameter_variable(ids[index]);
                    parameters.emplace(ids[index], argument);
                    arguments.push_back(std::move(argument));
                }
                const auto &operation_ids = checker_.symbols_.parameters.at(operation->operation);
                for (std::size_t i = 0; i < operation_ids.size(); ++i) {
                    const auto position = ids.size() + i;
                    auto argument = position < callee_syntax.generic_arguments.size()
                        ? supplied_argument(
                              operation_ids[i], callee_syntax.generic_arguments[position])
                        : parameter_variable(operation_ids[i]);
                    parameters.emplace(operation_ids[i], argument);
                    arguments.push_back(std::move(argument));
                }
                match_call_parameters(checker_.parameter_types(operation->operation->parameters),
                    actuals, actual_sources, parameters, 0, operation->effect.file_index);
                arguments.clear();
                for (const auto id : ids)
                    arguments.emplace_back(parameters.at(id));
                for (const auto id : operation_ids)
                    arguments.emplace_back(parameters.at(id));
                calls_.insert_or_assign(&expression, Call { nullptr, arguments, parameters });
                solver_.equate(result,
                    from_type(checker_.operation_result_type(*operation->operation), parameters,
                        operation->effect.file_index),
                    origin(expression.span));
                return;
            }
        }
        if (callee.kind == Expr::Kind::TypeConstructor && callee.type_expression.has_value()) {
            const auto target = checker_.type_of(*callee.type_expression);
            solver_.equate(result, from_type(target), origin(expression.span));
            if (target.kind == HIRType::Kind::Slice && target.arguments.size() == 1
                && actuals.size() == 2) {
                solver_.coerce(actuals[0],
                    pointer(
                        from_type(checker_.type_table_.records[target.arguments.front().type_id()]),
                        target.read_only),
                    origin(expression.span));
                solver_.equate(actuals[1],
                    from_type(checker_.builtin_type(
                        checker_.types_.at(SymbolKey { core_module, "usize" }).declaration,
                        "usize")),
                    origin(expression.span));
            }
            return;
        }
        if (callee.kind == Expr::Kind::Name && callee.value == "ptr_cast"
            && callee_syntax.generic_arguments.size() == 1
            && checker_.checked_generic_arguments_.at(&callee_syntax.generic_arguments.front())
                .is_type()) {
            solver_.equate(result,
                from_type(checker_.type_table_.records[checker_.checked_generic_arguments_
                        .at(&callee_syntax.generic_arguments.front())
                        .type_id()]),
                origin(expression.span));
            if (actuals.size() == 1)
                solver_.require_pointer(actuals.front(), origin(expression.span));
            return;
        }
        const auto *found = callee.kind == Expr::Kind::Name
            ? checker_.lookup_callee(callee, checker_.current_file_)
            : checker_.resolve_selector(callee, checker_.current_file_)
                  .module_member.get<FunctionRef>();
        if (found) {
            const auto &function = *found->declaration;
            if (function.is_control)
                return;
            std::unordered_map<SymbolId, GenericArgument> parameters;
            std::vector<GenericArgument> variables;
            const auto normalized_explicit = callee_syntax.generic_arguments.empty()
                ? std::optional<std::vector<GenericArgument>> { }
                : checker_.normalize_function_generic_arguments(function,
                      checker_.generic_arguments_of(callee_syntax.generic_arguments),
                      expression.span);
            const auto &ids = checker_.symbols_.parameters.at(&function);
            for (std::size_t index = 0; index < ids.size(); ++index) {
                auto variable = normalized_explicit && index < normalized_explicit->size()
                    ? from_argument((*normalized_explicit)[index])
                    : parameter_variable(ids[index]);
                parameters.emplace(ids[index], variable);
                variables.push_back(std::move(variable));
            }
            bind_constant_arguments(function, expression, parameters, found->file_index);
            auto &call = calls_
                             .emplace(&expression,
                                 Call { &function, std::move(variables), std::move(parameters) })
                             .first->second;
            std::vector<SemanticParameter> signature;
            signature.reserve(function.parameters.size());
            for (const auto &parameter : function.parameters)
                signature.push_back(
                    { checker_.signature_type(parameter.type), parameter.variadic });
            if (std::ranges::any_of(signature, [](const auto &p) { return p.type.tuple_pack; })) {
                tuple_calls_.push_back({ &expression, std::move(signature), std::move(actuals),
                    std::move(actual_sources), found->file_index });
                return;
            }
            match_call_parameters(
                signature, actuals, actual_sources, call.arguments, 0, found->file_index);
            finish_call(expression, found->file_index);
            return;
        }
        if (const auto target = checker_.conversion_target(expression)) {
            const auto id = from_type(*target);
            solver_.equate(result, id, origin(expression.span));
            const auto &record = checker_.type_table_.records[id];
            if (record.is_newtype() && record.fields.size() == actuals.size()) {
                for (std::size_t i = 0; i < actuals.size(); ++i)
                    solver_.coerce(actuals[i],
                        from_type(checker_.type_table_.records[record.fields[i].type]),
                        origin(actual_sources[i]->span));
            }
            return;
        }
        if (callee.kind == Expr::Kind::Name && callee.value == "panic") {
            solver_.equate(result, constructed(HIRType::Kind::Never), origin(expression.span));
            return;
        }
        if (callee.kind == Expr::Kind::Selector && !callee.children.empty()) {
            if (const auto owner = checker_.explicit_instance(*callee.children.front())) {
                methods_.emplace(&expression,
                    MethodCall { .callee = &callee,
                        .call_syntax = &callee_syntax,
                        .actuals = std::move(actuals),
                        .sources = std::move(actual_sources),
                        .result = result,
                        .explicit_target = owner->second,
                        .explicit_interface = owner->first });
                return;
            }
        }
        if (callee.kind == Expr::Kind::Selector && !callee.children.empty()) {
            const auto &base_syntax = *callee.children.front();
            const auto &resolved = checker_.resolve_selector(callee, checker_.current_file_);
            const auto *explicit_arguments = &base_syntax.generic_arguments;
            if (const auto *effect = resolved.owner_effect) {
                const auto &declaration = *effect->declaration;
                const auto *operation = resolved.operation;
                if (operation) {
                    std::unordered_map<SymbolId, GenericArgument> parameters;
                    std::vector<GenericArgument> variables;
                    const auto &ids = checker_.symbols_.parameters.at(&declaration);
                    const auto explicit_effect = checker_.generic_arguments_of(*explicit_arguments);
                    const auto normalized_effect = explicit_effect.empty()
                        ? std::optional<std::vector<GenericArgument>> { }
                        : checker_.normalize_generic_parameter_arguments(ids, explicit_effect,
                              effect->file_index, expression.span,
                              "wrong number of effect type arguments");
                    for (std::size_t index = 0; index < ids.size(); ++index) {
                        auto term = normalized_effect && index < normalized_effect->size()
                            ? from_argument((*normalized_effect)[index])
                            : parameter_variable(ids[index]);
                        parameters.emplace(ids[index], term);
                        variables.push_back(std::move(term));
                    }
                    const auto &operation_ids = checker_.symbols_.parameters.at(&*operation);
                    const auto explicit_operation
                        = checker_.generic_arguments_of(callee_syntax.generic_arguments);
                    const auto normalized_operation = explicit_operation.empty()
                        ? std::optional<std::vector<GenericArgument>> { }
                        : checker_.normalize_generic_parameter_arguments(operation_ids,
                              explicit_operation, effect->file_index, expression.span,
                              "wrong number of effect operation generic arguments");
                    for (std::size_t i = 0; i < operation_ids.size(); ++i) {
                        auto argument = normalized_operation && i < normalized_operation->size()
                            ? from_argument((*normalized_operation)[i])
                            : parameter_variable(operation_ids[i]);
                        parameters.emplace(operation_ids[i], argument);
                        variables.push_back(std::move(argument));
                    }
                    match_call_parameters(checker_.parameter_types(operation->parameters), actuals,
                        actual_sources, parameters, 0, effect->file_index);
                    variables.clear();
                    for (const auto id : ids)
                        variables.emplace_back(parameters.at(id));
                    for (const auto id : operation_ids)
                        variables.emplace_back(parameters.at(id));
                    calls_.insert_or_assign(&expression, Call { nullptr, variables, parameters });
                    solver_.equate(result,
                        from_type(checker_.operation_result_type(*operation), parameters,
                            effect->file_index),
                        origin(expression.span));
                    return;
                }
            }
            if (const auto *found = resolved.owner_type) {
                if (resolved.enum_type && resolved.variant) {
                    collect_variant(expression, resolved, *explicit_arguments, actuals, result);
                    return;
                }
                if (found->declaration->kind == TypeDecl::Kind::Interface) {
                    if (!actuals.empty()) {
                        auto interface = checker_.builtin_type(
                            found->declaration, found->declaration->name);
                        interface.arguments = checker_.generic_arguments_of(*explicit_arguments);
                        MethodCall method;
                        method.callee = &callee;
                        method.call_syntax = &callee_syntax;
                        method.base = actuals.front();
                        method.actuals = std::move(actuals);
                        method.sources = std::move(actual_sources);
                        method.result = result;
                        method.explicit_interface = std::move(interface);
                        methods_.emplace(&expression, std::move(method));
                    }
                    return;
                }
                const auto method = checker_.methods_.find(
                    { checker_.symbols_.id(found->declaration), callee.value });
                if (method != checker_.methods_.end()) {
                    auto owner_type
                        = checker_.builtin_type(found->declaration, found->declaration->name);
                    owner_type.arguments = checker_.generic_arguments_of(*explicit_arguments);
                    if (base_syntax.kind == Expr::Kind::Name && base_syntax.value == self_type_name)
                        owner_type = checker_.type_of(*checker_.current_function_->owner_target());
                    else if (owner_type.arguments.empty()) {
                        const auto current_owner = checker_.current_function_
                                && checker_.current_function_->owner_target()
                            ? std::optional<HIRType> { checker_.resolve_alias(
                                  checker_.type_of(*checker_.current_function_->owner_target())) }
                            : std::nullopt;
                        const bool same_owner = current_owner
                            && checker_.declaration_for(*current_owner) == found->declaration;
                        for (const auto id : checker_.symbols_.parameters.at(found->declaration)) {
                            auto argument = parameter_variable(id);
                            if (same_owner)
                                owner_defaults_.push_back({ argument,
                                    from_argument(
                                        current_owner->arguments[owner_type.arguments.size()]),
                                    expression.span });
                            owner_type.arguments.push_back(std::move(argument));
                        }
                    }
                    methods_.emplace(&expression,
                        MethodCall { .callee = &callee,
                            .call_syntax = &callee_syntax,
                            .actuals = std::move(actuals),
                            .sources = std::move(actual_sources),
                            .result = result,
                            .type_owned = true,
                            .explicit_target = std::move(owner_type) });
                    return;
                }
            }
            if (resolved.module_member.state != ModuleMemberResolution::State::NotModule)
                return;
            // A pack expansion in brackets cannot be an index into a field
            // containing function pointers.
            if (!std::ranges::any_of(callee_syntax.generic_arguments,
                    &GenericArgumentSyntax::expansion))
                pointer_calls_.emplace(&expression, collect(callee_syntax));
            methods_.emplace(&expression,
                MethodCall { .callee = &callee,
                    .call_syntax = &callee_syntax,
                    .base = collect(base_syntax),
                    .actuals = std::move(actuals),
                    .sources = std::move(actual_sources),
                    .result = result,
                    .receiver_form = true });
        } else if (callee.kind != Expr::Kind::Name) {
            pointer_calls_.emplace(&expression, collect(callee_syntax));
        }
    }

    void finish_call(const Expr &expression, std::size_t file)
    {
        auto &call = calls_.at(&expression);
        const auto &parameters = call.arguments;
        const auto &function = *call.function;
        const auto &ids = checker_.symbols_.parameters.at(&function);
        for (std::size_t i = 0; i < ids.size(); ++i)
            call.parameters[i] = parameters.at(ids[i]);
        apply_function_constraints(function, parameters, expression.span);
        solver_.equate(nodes_.at(&expression),
            from_type(
                function.return_type ? checker_.signature_type(*function.return_type) : unit_type(),
                parameters, file),
            origin(expression.span));
    }

    bool match_call_parameters(const std::vector<SemanticParameter> &signature,
        const std::vector<TypeId> &actuals, const std::vector<const Expr *> &sources,
        std::unordered_map<SymbolId, GenericArgument> &parameters, std::size_t offset = 0,
        std::optional<std::size_t> file = std::nullopt, const TypeSolution *solution = nullptr)
    {
        const auto pack_symbol = signature.empty() ? 0 : signature.back().type.parameter;
        const auto generic = checker_.symbols_.generic_parameters.find(pack_symbol);
        const bool pack = !signature.empty() && signature.back().variadic
            && generic != checker_.symbols_.generic_parameters.end() && generic->second.variadic;
        const auto fixed = signature.size() - static_cast<std::size_t>(pack);
        // Determine tuple arity before adding conversions, including for a
        // tuple parameter that shares the variadic argument pack.
        if (pack && !parameters.at(pack_symbol).is_pack()) {
            std::vector<GenericArgument> elements;
            for (std::size_t i = fixed - std::min(fixed, offset); i < actuals.size(); ++i)
                elements.emplace_back(actuals[i]);
            parameters.at(pack_symbol) = GenericArgument(std::move(elements));
        }
        if (solution) {
            bool pending = false;
            bool dependent = false;
            for (std::size_t i = 0; i < actuals.size() && i + offset < fixed; ++i) {
                const auto &pattern = signature[i + offset].type;
                if (!pattern.tuple_pack)
                    continue;
                const auto symbol
                    = checker_.type_table_.records[pattern.arguments.back().type_id()].parameter;
                if (!parameters.contains(symbol) || parameters.at(symbol).is_pack())
                    continue;
                const auto &actual = checker_.type_table_.records[solution->resolve(actuals[i])];
                // Any occurrence of the pack can supply the arity. A rigid
                // parameter is still unknown even after unification.
                if (actual.kind != HIRType::Kind::Tuple || actual.tuple_pack) {
                    pending = true;
                    dependent |= actual.parameter || actual.tuple_pack
                        || (actual.kind == HIRType::Kind::Common
                            && analysis_.inspect(actual.id).dependent);
                    continue;
                }
                std::vector<GenericArgument> elements;
                for (std::size_t j = pattern.arguments.size() - 1; j < actual.arguments.size(); ++j)
                    elements.emplace_back(parameter_variable(symbol));
                parameters.at(symbol) = GenericArgument(std::move(elements));
                pending = false;
            }
            if (pending) {
                dependent_tuple_shape_ |= dependent && !checker_.active_generic_parameters_.empty();
                return false;
            }
        }
        for (std::size_t index = 0; index < actuals.size(); ++index) {
            if (pack && index + offset >= fixed)
                break;
            const auto *parameter = argument_parameter(signature, index + offset);
            if (parameter)
                solver_.coerce(actuals[index], from_type(parameter->type, parameters, file),
                    origin(sources[index]->span));
        }
        if (!pack)
            return true;
        const auto &elements = parameters.at(pack_symbol).pack();
        const auto first = fixed - std::min(fixed, offset);
        for (std::size_t index = first; index < actuals.size() && index - first < elements.size();
            ++index)
            solver_.coerce(
                actuals[index], elements[index - first].type_id(), origin(sources[index]->span));
        return true;
    }

    void apply_function_constraints(const FuncDecl &function,
        const std::unordered_map<SymbolId, GenericArgument> &parameters, SourceSpan call_span)
    {
        if (!function.parameters.empty()
            && checker_.is_type_pack_parameter(function.parameters.back()))
            return;
        GenericBindings bindings;
        for (const auto &[parameter, argument] : parameters)
            bindings.bind(parameter, argument);
        TypeSubstitution substitution(checker_.type_table_, bindings);
        const auto found = checker_.constraints_.find(&function);
        if (found == checker_.constraints_.end())
            return;
        auto instantiated = found->second;
        const auto checkpoint = checker_.diagnostics_.checkpoint();
        instantiated.substitute(checker_.type_table_, substitution);
        if (checker_.diagnostics_.changed_since(checkpoint)) {
            DiagnosticRecord note(checker_.current_file_, call_span,
                std::format("while instantiating function {}", function.name));
            note.severity = DiagnosticSeverity::Note;
            checker_.diagnostics_.push_back(std::move(note));
            return;
        }
        call_span.file_index = checker_.current_file_;
        for (auto constraint : constant_queries(instantiated)) {
            constraint.origins.insert(constraint.origins.begin(), call_span);
            constant_requirements_.add(
                constraint.payload, constraint.origins, checker_.type_table_);
        }
        for (const auto &constraint : type_queries(instantiated))
            solver_.require_type(constraint.payload, inherited_origin(constraint.origins));
    }

    bool collect_interface_arguments(const HIRType &subject, const HIRType &constraint,
        const std::unordered_map<SymbolId, GenericArgument> &outer, std::size_t origin)
    {
        const auto required = checker_.resolve_alias(constraint);
        std::vector<HIRType> candidates;
        if (subject.parameter) {
            for (const auto bound : checker_.interface_bounds(subject))
                candidates.push_back(checker_.type_table_.records[bound]);
        } else {
            const auto matches = checker_.symbols_.instances.find(
                checker_.type_table_, std::nullopt, checker_.type_table_.intern(subject));
            for (const auto &match : matches) {
                const auto &instance = checker_.symbols_.instances.entries[match.instance];
                std::vector<SymbolId> ids;
                ids.reserve(instance.parameters.size());
                for (const auto &p : instance.parameters)
                    ids.push_back(p.symbol);
                TypeSubstitution substitution(checker_.type_table_, ids, match.arguments);
                candidates.push_back(
                    checker_.type_table_.records[substitution.apply(instance.interface_type)]);
            }
        }
        const auto requirement = from_type(required, outer);
        std::erase_if(candidates, [&](const auto &candidate) {
            if (checker_.resolve_alias(candidate).symbol != required.symbol)
                return true;
            auto probe = solver_;
            probe.equate(requirement, from_type(candidate), origin);
            const auto solution = probe.unify();
            return !solution.errors.empty() || !solution.constants.conflicts.empty();
        });
        if (candidates.size() != 1)
            return false;
        solver_.equate(requirement, from_type(candidates.front()), origin);
        return true;
    }

    TypeChecker &checker_;
    TypeSolver solver_;
    TypeAnalysis analysis_;
    ConstraintSet constant_requirements_;
    std::unordered_map<const Expr *, TypeId> checked_;
    std::unordered_map<const Expr *, TypeId> nodes_;
    struct OwnerDefault {
        GenericArgument argument;
        GenericArgument value;
        SourceSpan span;
    };
    std::vector<OwnerDefault> owner_defaults_;
    std::vector<std::pair<const Expr *, const TypeDecl *>> enum_constructors_;
    std::unordered_map<const Expr *, TypeId> member_accesses_;
    std::unordered_map<const Expr *, TypeId> indices_;
    std::unordered_map<const Expr *, TypeId> slices_;
    std::unordered_map<const Expr *, TypeId> pointer_operations_;
    std::unordered_map<const Expr *, TypeId> pointer_calls_;
    struct Call {
        const FuncDecl *function = nullptr;
        std::vector<GenericArgument> parameters;
        std::unordered_map<SymbolId, GenericArgument> arguments;
    };
    std::unordered_map<const Expr *, Call> calls_;
    struct TupleCall {
        const Expr *call;
        std::vector<SemanticParameter> signature;
        std::vector<TypeId> actuals;
        std::vector<const Expr *> sources;
        std::size_t file;
    };
    std::vector<TupleCall> tuple_calls_;
    bool dependent_tuple_shape_ = false;
    struct MethodCall {
        const Expr *callee = nullptr;
        const Expr *call_syntax = nullptr;
        TypeId base = 0;
        std::vector<TypeId> actuals;
        std::vector<const Expr *> sources;
        TypeId result = 0;
        bool receiver_form = false;
        bool type_owned = false;
        std::optional<HIRType> explicit_target = std::nullopt;
        std::optional<HIRType> explicit_interface = std::nullopt;
        std::optional<TypeChecker::MethodSelection> selection = std::nullopt;
        std::vector<GenericArgument> arguments = { };
    };
    std::unordered_map<const Expr *, MethodCall> methods_;
};

// Recovery is checker-only: a failed binding has no invented HIR type.
// Walk expression dependencies, not names appearing in unrelated lexical scopes.
bool TypeChecker::depends_on_error(const Expr &expression) const
{
    if (expression.kind == Expr::Kind::Name) {
        const auto *binding = local_binding(expression.value);
        return binding && binding->state == SemanticState::Poisoned;
    }
    return std::ranges::any_of(
        expression.children, [&](const auto &child) { return depends_on_error(*child); });
}

void TypeChecker::check_error_dependencies(const Expr &expression)
{
    // Check independent operands, but do not demand a type for an operation
    // whose input is already invalid. Callees are references, not value operands.
    for (std::size_t index = 0; index < expression.children.size(); ++index) {
        const auto &child = *expression.children[index];
        if (depends_on_error(child)) {
            check_error_dependencies(child);
        } else if (expression.kind == Expr::Kind::Call && index == 0) {
            check_member_reference(child, current_file_);
        } else if (child.kind != Expr::Kind::Null) {
            infer_expression(child);
        }
    }
}

std::optional<HIRType> TypeChecker::infer_expression(
    const Expr &expression, const HIRType *expected, ExpectedTypeDiagnosticOwner diagnostic_owner)
{
    if (expression_depth_ == 0
        && (!diagnostics_.empty() || facts_.deferred_functions.contains(current_function_))
        && depends_on_error(expression)) {
        check_error_dependencies(expression);
        return std::nullopt;
    }
    const bool root = expression_depth_++ == 0;
    std::vector<DiagnosticRecord> constraint_errors;
    const auto previous_diagnostics = diagnostics_.size();
    auto saved_selectors
        = root ? std::move(selector_resolutions_) : decltype(selector_resolutions_) { };
    if (root) {
        selector_resolutions_.clear();
        refresh_expression_syntax(expression);
        solved_expression_types_.clear();
        solved_call_arguments_.clear();
        solved_method_arguments_.clear();
        solved_method_owner_arguments_.clear();
        ExpressionConstraints constraints { *this };
        if (diagnostics_.size() == previous_diagnostics)
            constraint_errors = constraints.solve(expression, expected);
        if (constraints.deferred() || diagnostics_.size() != previous_diagnostics) {
            --expression_depth_;
            selector_resolutions_ = std::move(saved_selectors);
            solved_expression_types_.clear();
            solved_call_arguments_.clear();
            solved_method_arguments_.clear();
            solved_method_owner_arguments_.clear();
            return std::nullopt;
        }
    }
    const auto result = check_expression(expression, expected);
    const bool caller_reports_type_mismatch = root
        && diagnostic_owner == ExpectedTypeDiagnosticOwner::Caller && expected != nullptr
        && result.has_value() && result->kind != HIRType::Kind::Never
        && ConstraintEvaluator(type_table_)
               .evaluate(
                   Constraint { BinaryTypeConstraint(BinaryTypeConstraint::Kind::Equal,
                                    type_table_.intern(*result), type_table_.intern(*expected)),
                       { } })
               .failure();
    if (root && diagnostics_.size() == previous_diagnostics && !constraint_errors.empty()
        && !caller_reports_type_mismatch) {
        diagnostics_.push_back(constraint_errors.front());
    }
    --expression_depth_;
    if (root) {
        selector_resolutions_ = std::move(saved_selectors);
        solved_expression_types_.clear();
        solved_call_arguments_.clear();
        solved_method_arguments_.clear();
        solved_method_owner_arguments_.clear();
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
    active_span_.file_index = current_file_;
    if (const auto *global = lookup_global(expression)) {
        if (global->declaration->is_private
            && module_key(global->file_index) != module_key(current_file_)) {
            report(current_file_,
                "private global variable cannot be referenced from another module",
                expression.span);
            return std::nullopt;
        }
        auto type = check_global(*global);
        if (type) {
            facts_.resolved_expressions[&expression].global = global->declaration;
            if (expected && !same_type(*type, *expected)
                && convert_expression(expression, *type, *expected))
                type = *expected;
            facts_.expression_types[&expression] = type_table_.intern(*type);
        }
        return type;
    }
    const VarDecl *constant_binding = nullptr;
    std::optional<TypeId> constant_binding_type;
    if (expression.kind == Expr::Kind::Name && is_local_name(expression.value)) {
        const auto *local = local_binding(expression.value);
        if (local && local->read_only && local->constant_declaration && local->type) {
            constant_binding = local->constant_declaration;
            constant_binding_type = local->type;
        }
    } else if (const auto *global_constant = lookup_constant_binding(expression)) {
        if (const auto found = facts_.constant_binding_types.find(global_constant);
            found != facts_.constant_binding_types.end()) {
            constant_binding = global_constant;
            constant_binding_type = found->second;
        }
    }
    if (constant_binding && constant_binding_type) {
        const auto source = std::ranges::find_if(constant_bindings_,
            [&](const auto &entry) { return entry.second.declaration == constant_binding; });
        if (source != constant_bindings_.end() && constant_binding->is_private
            && module_key(source->second.file_index) != module_key(current_file_)) {
            report(current_file_, "private const binding cannot be referenced from another module",
                expression.span);
            return std::nullopt;
        }
        auto type = type_table_.records[*constant_binding_type];
        facts_.resolved_expressions[&expression].constant_binding = constant_binding;
        if (expected && !same_type(type, *expected)
            && convert_expression(expression, type, *expected))
            type = *expected;
        facts_.expression_types[&expression] = type_table_.intern(type);
        return type;
    }
    const bool constant_location_projection
        = constant_context_depth_ == 0 && constant_location_root(expression) != nullptr;
    if (auto constant = expression_constant(expression)) {
        if (!constant_location_projection) {
            auto type = constant_type(*constant);
            if (expected && !constant->is_typed()
                && constant->category() == ConstantExpression::Category::String
                && type_table_.is_byte_slice(type_table_.intern(*expected)))
                type = *expected;
            const bool untyped_integer
                = constant->category() == ConstantExpression::Category::Integer
                && !constant->is_typed();
            const bool untyped_float
                = constant->category() == ConstantExpression::Category::Floating
                && !constant->is_typed();
            if (untyped_integer || untyped_float) {
                const bool generic_expected = expected
                    && (is_current_type_parameter(*expected)
                        || (expected->kind == HIRType::Kind::Common
                            && contains_current_type_parameter(*expected)));
                const auto target_float = expected
                    ? type_table_.float_type(type_table_.intern(*expected))
                    : std::nullopt;
                if (expected && ((untyped_integer && is_integer_type(*expected)) || target_float))
                    type = *expected;
                else if (generic_expected) {
                    type = *expected;
                    (void)numeric_or_deferred_type(type, untyped_float);
                } else if (untyped_float && expected && is_integer_type(*expected)) {
                    report(current_file_,
                        "floating-point constant requires an explicit integer conversion",
                        expression.span);
                }
                if (is_integer_type(type) || type_table_.float_type(type_table_.intern(type))
                    || generic_expected) {
                    Constraint representable { Representable(*constant, type_table_.intern(type)),
                        { active_span_ } };
                    if (const auto valid = ConstraintEvaluator(type_table_).evaluate(representable);
                        valid.failure())
                        report(current_file_,
                            untyped_integer && is_integer_type(type)
                                ? "integer constant is out of range for `" + type.name + "`"
                                : untyped_integer
                                    && type_table_.float_type(type_table_.intern(type))
                                ? "integer constant cannot be represented exactly in `" + type.name
                                    + "`"
                                : "numeric constant cannot be represented in `" + type.name + "`",
                            expression.span);
                    else if (valid.deferred())
                        require_constant(std::move(representable));
                }
            }
            if (constant->kind != ConstantExpression::Kind::Parameter)
                require_constant(
                    { UnaryConstantConstraint(UnaryConstantConstraint::Kind::Defined, *constant),
                        { active_span_ } });
            facts_.resolved_expressions[&expression].constant = *constant;
            if (expected && !same_type(type, *expected)
                && convert_expression(expression, type, *expected))
                type = *expected;
            facts_.expression_types.insert_or_assign(&expression, type_table_.intern(type));
            return type;
        }
    }
    std::optional<HIRType> result;
    switch (expression.kind) {
    case Expr::Kind::Integer:
        break;
    case Expr::Kind::Floating:
        result = builtin_type(default_float_type_, default_float_type_->name);
        break;
    case Expr::Kind::String:
        if (expression.c_string) {
            const auto byte_type = type_table_.intern(builtin_type(
                types_.at(SymbolKey { core_module, "__c_char" }).declaration, "__c_char"));
            result = type_table_.records[type_table_.pointer_type(byte_type, true)];
        } else {
            result = type_table_.records[byte_slice_type_];
        }
        break;
    case Expr::Kind::Boolean:
        result = builtin_type(bool_type_, bool_type_->name);
        break;
    case Expr::Kind::Null:
        if (expected != nullptr) {
            auto resolved = resolve_alias(*expected);
            if (resolved.kind == HIRType::Kind::Pointer || resolved.kind == HIRType::Kind::Slice
                || resolved.kind == HIRType::Kind::CFunction
                || is_current_type_parameter(*expected)) {
                result = *expected;
            }
        }
        if (!result.has_value()) {
            report(
                current_file_, "`nil` requires an expected pointer or slice type", expression.span);
        }
        break;
    case Expr::Kind::Name:
        result = infer_name(expression.value, expected, expression.generic_arguments);
        if (result && !is_local_name(expression.value)) {
            if (const auto *function = lookup_function(expression.value, current_file_)) {
                if (resolve_alias(*result).kind == HIRType::Kind::Function
                    || resolve_alias(*result).kind == HIRType::Kind::CFunction)
                    facts_.resolved_expressions[&expression].function = function->declaration;
            }
        }
        if (result.has_value() && current_file_ < imported_symbols_.size()) {
            const auto found = imported_symbols_[current_file_].find(expression.value);
            const auto *imported = found == imported_symbols_[current_file_].end()
                ? nullptr
                : std::get_if<ImportedVariant>(&found->second.target);
            if (imported != nullptr) {
                facts_.resolved_expressions[&expression].variant = imported->variant;
                enum_variant_expressions_.insert(&expression);
            }
        }
        if (result && !is_local_name(expression.value) && current_function_) {
            const auto &scope = current_parameters();
            if (const auto found = scope.find(expression.value); found != scope.end()
                && symbols_.generic_parameters.at(found->second).kind
                    != GenericParameter::Kind::Type)
                facts_.resolved_expressions[&expression].constant
                    = resolve_constant_syntax(expression, current_file_, scope);
        }
        break;
    case Expr::Kind::TypeConstructor:
        report(current_file_, "type constructor must be called", expression.span);
        break;
    case Expr::Kind::TupleLiteral: {
        HIRType tuple;
        tuple.kind = HIRType::Kind::Tuple;
        const auto context = expected ? resolve_alias(*expected) : HIRType { };
        if (context.kind == HIRType::Kind::Tuple
            && context.arguments.size() != expression.children.size()) {
            report(current_file_, "tuple initializer has the wrong number of components",
                expression.span);
            break;
        }
        for (std::size_t i = 0; i < expression.children.size(); ++i) {
            const auto *component = context.kind == HIRType::Kind::Tuple
                ? &type_table_.records[context.arguments[i].type_id()]
                : nullptr;
            const auto actual = infer_expression(
                *expression.children[i], component, ExpectedTypeDiagnosticOwner::Caller);
            if (!actual)
                break;
            if (component && !same_or_deferred_type(*actual, *component))
                report_type_mismatch(current_file_, "tuple component", *component, *actual,
                    expression.children[i]->span);
            tuple.arguments.emplace_back(type_table_.intern(*actual));
        }
        if (tuple.arguments.size() == expression.children.size())
            result = tuple;
        break;
    }
    case Expr::Kind::ArrayLiteral:
        result = infer_array_literal(expression);
        break;
    case Expr::Kind::Selector:
        result = infer_selector(expression, expected);
        break;
    case Expr::Kind::Slice:
        result = infer_slice(expression);
        break;
    case Expr::Kind::Bracket:
        result = infer_index(expression);
        break;
    case Expr::Kind::StructLiteral:
        result = infer_struct_literal(expression);
        break;
    case Expr::Kind::Unary:
        facts_.scalar_operators[&expression] = resolve_scalar_operator(expression.syntax_operator);
        result = infer_unary(expression);
        break;
    case Expr::Kind::Binary:
        facts_.scalar_operators[&expression] = resolve_scalar_operator(expression.syntax_operator);
        result = infer_binary(facts_.scalar_operators.at(&expression), *expression.children[0],
            *expression.children[1], expression.span);
        if (result
            && scalar_operator_kind(facts_.scalar_operators.at(&expression))
                == ScalarOperatorKind::Equality) {
            resolve_equality(expression);
        }
        break;
    case Expr::Kind::TypePredicate:
        report(current_file_, "type predicate requires concrete type arguments", expression.span);
        break;
    case Expr::Kind::Call:
        result = infer_call(expression, expected);
        break;
    case Expr::Kind::Handle:
        result = infer_handle(expression, expected);
        break;
    case Expr::Kind::Catch:
        result = infer_catch(expression, expected);
        break;
    case Expr::Kind::Resume:
        result = infer_resume(expression);
        break;
    case Expr::Kind::FunctionLiteral: {
        HIRType signature;
        if (expected)
            signature = resolve_alias(*expected);
        else if (expression.function_return_type
            && std::ranges::all_of(
                expression.function_parameters, [](const auto &p) { return p.type.has_value(); })) {
            signature.kind = HIRType::Kind::Function;
            auto append = [&](const TypeExpr &type) {
                signature.arguments.emplace_back(type_table_.intern(resolve_type_syntax(
                    type, current_file_, symbols_.scopes.at(current_function_))));
            };
            append(*expression.function_return_type);
            for (auto &p : expression.function_parameters)
                append(*p.type);
        } else if (!expression.function_return_type && expression.function_parameters.empty()
            && !expression.body.empty() && block_can_fall_through(expression.body, facts_)) {
            // A zero-argument block literal with no value result has an
            // unambiguous unit signature and may be invoked directly.
            signature.kind = HIRType::Kind::Function;
            signature.arguments.emplace_back(type_table_.intern(unit_type()));
        }
        if (signature.kind != HIRType::Kind::Function) {
            report(current_file_, "function literal requires an expected function type",
                expression.span);
            break;
        }
        if (signature.arguments.size() != expression.function_parameters.size() + 1) {
            report(current_file_, "function literal parameter count does not match its type",
                expression.span);
            break;
        }
        const auto result_type = signature.arguments.front().type_id();
        scopes_.emplace_back();
        bool valid = true;
        for (std::size_t index = 0; index < expression.function_parameters.size(); ++index) {
            const auto &parameter = expression.function_parameters[index];
            const auto parameter_type = signature.arguments[index + 1].type_id();
            if (parameter.type) {
                const auto annotated = resolve_type_syntax(
                    *parameter.type, current_file_, symbols_.scopes.at(current_function_));
                if (!type_table_.equivalent(type_table_.intern(annotated), parameter_type)) {
                    report_type_mismatch(current_file_, "function literal parameter",
                        type_table_.records[parameter_type], annotated, parameter.span);
                    valid = false;
                }
                facts_.checked_type_expressions.insert_or_assign(
                    &*parameter.type, type_table_.intern(annotated));
            }
            add_local(parameter.name, type_table_.records[parameter_type]);
        }
        if (expression.function_return_type) {
            const auto annotated = resolve_type_syntax(*expression.function_return_type,
                current_file_, symbols_.scopes.at(current_function_));
            if (!type_table_.equivalent(type_table_.intern(annotated), result_type)) {
                report_type_mismatch(current_file_, "function literal result",
                    type_table_.records[result_type], annotated, expression.span);
                valid = false;
            }
            facts_.checked_type_expressions.insert_or_assign(
                &*expression.function_return_type, type_table_.intern(annotated));
        }
        auto &closure = facts_.closures[&expression];
        closure.parameters = active_generic_parameters_;
        active_closures_.emplace_back(&expression, scopes_.size() - 1);
        auto outer_handlers = std::move(handler_scopes_);
        handler_scopes_.clear();
        auto outer_result = std::exchange(handler_result_type_, type_table_.records[result_type]);
        auto outer_loop = std::exchange(current_loop_, nullptr);
        const auto outer_branch = std::exchange(branch_context_, BranchContext::Ordinary);
        auto outer_inference = std::exchange(inferring_handler_result_, false);
        const auto outer_depth = std::exchange(expression_depth_, 0);
        auto outer_types = std::move(solved_expression_types_);
        auto outer_calls = std::move(solved_call_arguments_);
        auto outer_methods = std::move(solved_method_arguments_);
        auto outer_method_owner_arguments = std::move(solved_method_owner_arguments_);
        if (expression.function_uses)
            for (auto &use : *expression.function_uses) {
                auto effect = resolve_type_syntax(
                    use, current_file_, symbols_.scopes.at(current_function_));
                if (!effect.effect_declaration)
                    report(current_file_, "expected named effect", use.span);
                facts_.checked_type_expressions[&use] = type_table_.intern(effect);
                closure.effects.push_back(type_table_.intern(effect));
            }
        if (expression.function_expression_body) {
            auto body = infer_expression(
                *expression.function_expression_body, &type_table_.records[result_type]);
            if (body && body->kind != HIRType::Kind::Never
                && !same_or_deferred_type(*body, type_table_.records[result_type]))
                report_type_mismatch(current_file_, "function literal result",
                    type_table_.records[result_type], *body, expression.span);
        } else {
            check_block(expression.body, false);
            if (!is_unit_type(type_table_.records[result_type])
                && !(facts_.deferred_functions.contains(current_function_)
                    && !active_generic_parameters_.empty())
                && block_can_fall_through(expression.body, facts_))
                report(current_file_, "function literal must return a value", expression.span);
        }
        expression_depth_ = outer_depth;
        solved_expression_types_ = std::move(outer_types);
        solved_call_arguments_ = std::move(outer_calls);
        solved_method_arguments_ = std::move(outer_methods);
        solved_method_owner_arguments_ = std::move(outer_method_owner_arguments);
        inferring_handler_result_ = outer_inference;
        current_loop_ = outer_loop;
        branch_context_ = outer_branch;
        handler_result_type_ = outer_result;
        active_closures_.pop_back();
        handler_scopes_ = std::move(outer_handlers);
        scopes_.pop_back();
        std::ranges::sort(closure.effects);
        auto [first, last] = std::ranges::unique(closure.effects);
        closure.effects.erase(first, last);
        if (expected && adapting_closure_ != &expression) {
            for (auto effect : closure.effects)
                if (!std::ranges::contains(signature.function_effects, effect))
                    report(current_file_,
                        "function literal requires an effect absent from its expected function "
                        "type",
                        expression.span);
        } else
            signature.function_effects = closure.effects;
        if (valid)
            result = signature;
        break;
    }
    case Expr::Kind::Block:
        scopes_.emplace_back();
        check_handler_body(expression.body, nullptr);
        scopes_.pop_back();
        result = unit_type();
        break;
    }
    if (result.has_value()) {
        if (current_function_ != nullptr && bool(current_function_->owner_target()))
            result = bind_self(*result, type_of(*current_function_->owner_target()));
        const bool logical = expression.kind == Expr::Kind::Binary
            && scalar_operator_kind(facts_.scalar_operators.at(&expression))
                == ScalarOperatorKind::Logical
            && expression.children.size() == 2;
        bool has_never_child = false;
        for (std::size_t index = 0; index < expression.children.size(); ++index) {
            const auto found = facts_.expression_types.find(expression.children[index].get());
            if (found != facts_.expression_types.end()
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
        if (expected != nullptr && adapting_closure_ != &expression
            && !same_type(*result, *expected)) {
            if (convert_expression(expression, *result, *expected))
                result = *expected;
        }
        normalize_type_identity(*result);
        if (expression.kind == Expr::Kind::Name && is_local_name(expression.value))
            local_value_expressions_.insert(&expression);
        facts_.expression_types.insert_or_assign(&expression, type_table_.intern(*result));
    }
    return result;
}

std::optional<HIRType> TypeChecker::check_handler_body(
    const std::vector<StmtPtr> &body, const HIRType *result_type)
{
    const auto checkpoint = diagnostics_.checkpoint();
    const auto previous_depth = std::exchange(expression_depth_, 0);
    auto previous_types = std::move(solved_expression_types_);
    auto previous_calls = std::move(solved_call_arguments_);
    auto previous_methods = std::move(solved_method_arguments_);
    auto previous_method_owner_arguments = std::move(solved_method_owner_arguments_);
    for (std::size_t index = 0; index < body.size(); ++index) {
        const auto &statement = *body[index];
        if (result_type && index + 1 == body.size() && statement.kind == Stmt::Kind::Expression)
            infer_expression(
                *statement.expression, result_type, ExpectedTypeDiagnosticOwner::Caller);
        else
            check_statement(statement);
    }
    expression_depth_ = previous_depth;
    solved_expression_types_ = std::move(previous_types);
    solved_call_arguments_ = std::move(previous_calls);
    solved_method_arguments_ = std::move(previous_methods);
    solved_method_owner_arguments_ = std::move(previous_method_owner_arguments);
    if (diagnostics_.changed_since(checkpoint))
        return std::nullopt;
    if (current_function_ && current_function_->is_control
        && facts_.deferred_functions.contains(current_function_))
        return never_type();
    auto result = block_can_fall_through(body, facts_) ? unit_type() : never_type();
    if (result.kind != HIRType::Kind::Never && !body.empty()
        && body.back()->kind == Stmt::Kind::Expression) {
        const auto found = facts_.expression_types.find(body.back()->expression.get());
        if (found == facts_.expression_types.end())
            return std::nullopt;
        result = type_table_.records[found->second];
    }
    facts_.block_types.insert_or_assign(&body, type_table_.intern(result));
    return result;
}

std::tuple<CheckedEffectDispatch, std::vector<HIRType>, bool> TypeChecker::check_control(
    const HandlerSelection &selection, const InterfaceMethod &operation, const FunctionRef &member,
    const HIRType *result_type, const CheckedExpressions *previous, const EffectOperationUse &use)
{
    const auto arity = use.arity;
    const auto saved_arity = std::exchange(variadic_arity_, arity);
    const auto &function = *member.declaration;
    auto saved_facts = std::move(facts_);
    facts_ = CheckedExpressions { };
    facts_.checked_type_expressions = selection.owner->types;
    facts_.parameter_value_types = saved_facts.parameter_value_types;
    if (previous)
        facts_.handler_selections = previous->handler_selections;
    auto saved_environment = std::exchange(handler_scopes_, selection.environment);
    auto saved_masks = std::exchange(disabled_handlers_, selection.masks);
    auto saved_scopes = std::move(scopes_);
    const auto saved_file = current_file_;
    const auto *saved_function = current_function_;
    const auto saved_result = handler_result_type_;
    const auto saved_argument = resume_argument_type_;
    const auto saved_inference = inferring_handler_result_;
    const auto saved_undetermined = handler_result_undetermined_;
    auto saved_candidates = std::move(handler_result_candidates_);
    auto saved_bindings = std::move(effect_arguments_);
    auto saved_parameters = std::exchange(active_generic_parameters_, selection.owner->parameters);
    auto saved_predicates = std::move(constraints_[&function]);
    const auto saved_loop = current_loop_;
    const auto saved_branch = std::exchange(branch_context_, BranchContext::Ordinary);
    const auto saved_diagnostics = diagnostics_.size();
    auto saved_effects = std::move(direct_effects_[&function]);
    auto saved_operation_uses = std::move(direct_operation_uses_[&function]);
    const auto &implementation = effect_implementations_[selection.implementation];
    effect_arguments_ = GenericBindings { };
    for (std::size_t i = 0; i < selection.arguments.size(); ++i)
        effect_arguments_.bind(implementation.parameters[i].symbol, selection.arguments[i]);
    const auto &member_ids = symbols_.parameters.at(&function);
    const auto &operation_ids = symbols_.parameters.at(&operation);
    const auto member_offset = function_parameter_offset(function);
    std::vector<GenericArgument> operation_generic_arguments;
    std::size_t operation_parameter_count = 0;
    for (std::size_t i = 0; i < operation_ids.size(); ++i) {
        const auto member_id = member_ids[member_offset + i];
        if (!use.arguments.empty()) {
            effect_arguments_.bind(member_id, use.arguments[i]);
            effect_arguments_.bind(operation_ids[i], use.arguments[i]);
            operation_generic_arguments.push_back(use.arguments[i]);
            continue;
        }
        const auto &parameter = symbols_.generic_parameters.at(member_id);
        if (parameter.variadic) {
            assert(arity);
            std::vector<GenericArgument> elements;
            elements.reserve(*arity);
            for (std::size_t element = 0; element < *arity; ++element) {
                GenericParameter item;
                item.symbol = symbols_.next++;
                if (!bounds(parameter.symbol).entries().empty()) {
                    auto bindings = effect_arguments_;
                    bindings.types.emplace(
                        parameter.symbol, type_table_.intern(HIRType { .parameter = item.symbol }));
                    TypeSubstitution substitution(type_table_, std::move(bindings));
                    auto constraints = bounds(parameter.symbol);
                    constraints.substitute(type_table_, substitution);
                    symbols_.bounds.emplace(item.symbol, std::move(constraints));
                }
                symbols_.generic_parameters.emplace(item.symbol, item);
                active_generic_parameters_.push_back(item);
                HIRType type;
                type.parameter = item.symbol;
                elements.emplace_back(type_table_.intern(type));
                ++operation_parameter_count;
            }
            operation_generic_arguments.emplace_back(elements);
            effect_arguments_.packs.insert_or_assign(member_id, elements);
            effect_arguments_.packs.insert_or_assign(operation_ids[i], std::move(elements));
        } else {
            active_generic_parameters_.push_back(parameter);
            ++operation_parameter_count;
            if (parameter.kind == GenericParameter::Kind::Type) {
                HIRType type;
                type.parameter = parameter.symbol;
                const auto type_id = type_table_.intern(type);
                effect_arguments_.types.emplace(operation_ids[i], type_id);
                operation_generic_arguments.emplace_back(type_id);
            } else {
                auto value = ConstantExpression::parameter_value(parameter.symbol);
                if (parameter.kind == GenericParameter::Kind::String)
                    value.string_type = true;
                else if (parameter.constant_type)
                    value.integer_type
                        = constant_integer_type(type_table_.records[*parameter.constant_type]);
                operation_generic_arguments.emplace_back(value);
                effect_arguments_.constants.emplace(operation_ids[i], std::move(value));
            }
        }
    }
    TypeSubstitution substitution(type_table_, effect_arguments_);
    for (auto &[syntax, type] : facts_.checked_type_expressions)
        type = substitution.apply(type);
    for (auto &[parameter, type] : facts_.parameter_value_types)
        type = substitution.apply(type);
    current_file_ = member.file_index;
    current_function_ = &function;
    if (function.uses)
        for (const auto &effect : *function.uses)
            refresh_type_syntax(effect);
    scopes_.emplace_back();
    for (const auto &parameter : function.parameters)
        add_function_parameter(parameter, function);
    handler_result_type_ = result_type ? std::optional<HIRType>(*result_type) : std::nullopt;
    resume_argument_type_ = TypeSubstitution(
        type_table_, symbols_.parameters.at(selection.declaration), selection.effect.arguments)
                                .apply(operation_result_type(operation));
    inferring_handler_result_ = !result_type;
    handler_result_undetermined_ = false;
    handler_result_candidates_.clear();
    current_loop_ = nullptr;
    disabled_handlers_.emplace_back(
        selection.owner->checked.get(), type_table_.intern(selection.effect));
    const auto body_result = check_handler_body(function.body, result_type);
    if (!body_result)
        handler_result_undetermined_ = true;
    else if (body_result->kind != HIRType::Kind::Never) {
        if (result_type && !same_or_deferred_type(*body_result, *result_type))
            report_type_mismatch(
                current_file_, "control result", *result_type, *body_result, function.span);
        handler_result_candidates_.push_back(*body_result);
    }
    auto candidates = std::move(handler_result_candidates_);
    const bool undetermined = handler_result_undetermined_;
    auto outward_effects = std::move(direct_effects_[&function]);
    auto outward_operation_uses = std::move(direct_operation_uses_[&function]);
    const auto exposed_effects
        = checked_effect_bound(function, outward_effects, result_type != nullptr);
    direct_effects_[&function] = std::move(saved_effects);
    direct_operation_uses_[&function] = std::move(saved_operation_uses);
    if (direct_operation_uses_[&function].empty())
        direct_operation_uses_.erase(&function);
    CheckedEffectDispatch dispatch;
    dispatch.function = &function;
    dispatch.file = member.file_index;
    dispatch.result = type_table_.intern(result_type ? *result_type : never_type());
    dispatch.arguments = selection.arguments;
    dispatch.arguments.insert(dispatch.arguments.end(), operation_generic_arguments.begin(),
        operation_generic_arguments.end());
    dispatch.generic_parameters = active_generic_parameters_;
    dispatch.operation_parameter_count = operation_parameter_count;
    dispatch.body = std::move(facts_);
    dispatch.constraints = std::move(constraints_[&function]);
    constraints_[&function] = std::move(saved_predicates);
    active_generic_parameters_ = saved_parameters;
    facts_ = std::move(saved_facts);
    scopes_ = std::move(saved_scopes);
    current_file_ = saved_file;
    current_function_ = saved_function;
    handler_result_type_ = saved_result;
    resume_argument_type_ = saved_argument;
    inferring_handler_result_ = saved_inference;
    handler_result_undetermined_ = saved_undetermined;
    handler_result_candidates_ = std::move(saved_candidates);
    effect_arguments_ = std::move(saved_bindings);
    current_loop_ = saved_loop;
    branch_context_ = saved_branch;
    if (result_type) {
        disabled_handlers_.emplace_back(
            selection.owner->checked.get(), type_table_.intern(selection.effect));
        for (const auto &effect : exposed_effects.uses)
            require_effect(effect, selection.owner->expression->handler->span);
        TypeSubstitution identity(type_table_, GenericBindings { });
        require_operation_uses(
            outward_operation_uses, identity, selection.owner->expression->handler->span);
        disabled_handlers_.pop_back();
    } else {
        diagnostics_.rollback(saved_diagnostics);
    }
    handler_scopes_ = std::move(saved_environment);
    disabled_handlers_ = std::move(saved_masks);
    variadic_arity_ = saved_arity;
    return std::tuple { std::move(dispatch), std::move(candidates), undetermined };
}

std::optional<HIRType> TypeChecker::infer_handle(const Expr &expression, const HIRType *expected)
{
    auto scope = std::make_shared<HandlerScope>();
    scope->expression = &expression;
    scope->file = current_file_;
    if (expression.handler && expression.handler->kind == Expr::Kind::FunctionLiteral) {
        scope->closure = true;
        scope->entry.emplace().kind = HIRType::Kind::Function;
    } else if (expression.handler) {
        const auto type = infer_expression(*expression.handler);
        if (type.has_value()) {
            scope->entry = *type;
            scope->closure = resolve_alias(*type).kind == HIRType::Kind::Function;
            scope->addressable = can_take_address(*expression.handler);
            scope->read_only = is_read_only(*expression.handler);
        } else {
            scope->state = SemanticState::Poisoned;
        }
    }
    auto &checked = facts_.handler_selections[&expression];
    if (!checked)
        checked = std::make_shared<CheckedHandlerScope>();
    checked->addressed_entry = false;
    checked->read_only_entry = scope->read_only;
    scope->checked = checked;
    scope->parameters = active_generic_parameters_;
    scope->types = facts_.checked_type_expressions;
    handler_scopes_.push_back(scope);

    bool valid = scope->state == SemanticState::Valid;
    std::optional<HIRType> result;
    if (!expression.children.empty()) {
        const auto body_result = infer_expression(*expression.children.front(),
            expression.handler ? nullptr : expected, ExpectedTypeDiagnosticOwner::Caller);
        valid &= body_result.has_value();
        if (body_result.has_value() && body_result->kind != HIRType::Kind::Never)
            result = body_result;
        else if (expected != nullptr)
            result = *expected;
        if (expected != nullptr && result && !same_or_deferred_type(*result, *expected))
            report_type_mismatch(current_file_, "with body result", *expected, *result,
                expression.children.front()->span);
    } else {
        scopes_.emplace_back();
        const auto body_result = check_handler_body(expression.body, expected);
        valid &= body_result.has_value();
        if (expected != nullptr) {
            result = *expected;
            if (body_result.has_value() && body_result->kind != HIRType::Kind::Never
                && !same_or_deferred_type(*body_result, *expected))
                report_type_mismatch(
                    current_file_, "with body result", *expected, *body_result, expression.span);
        } else {
            if (body_result.has_value() && body_result->kind != HIRType::Kind::Never)
                result = *body_result;
        }
        scopes_.pop_back();
    }

    if (!result && !expected) {
        const auto saved_checks = handler_checks_.size();
        std::vector<HIRType> candidates;
        bool undetermined = false;
        // Probes may discover forwarding to another binding in the same group.
        std::size_t index = 0;
        while (index < handler_checks_.size()) {
            const auto selection = handler_checks_[index++];
            if (selection.owner->checked != scope->checked)
                continue;
            const auto &members = effect_implementations_[selection.implementation].members;
            for (const auto &operation : selection.declaration->operations) {
                const auto &member = members.at(operation.name);
                if (!member.declaration->is_control)
                    continue;
                for (const auto &use : operation_uses(selection, operation, *member.declaration)) {
                    auto [dispatch, inferred, pending]
                        = check_control(selection, operation, member, nullptr, nullptr, use);
                    candidates.insert(candidates.end(), inferred.begin(), inferred.end());
                    undetermined |= pending;
                }
            }
        }
        handler_checks_.resize(saved_checks);
        for (const auto &candidate : candidates) {
            if (candidate.kind == HIRType::Kind::Never)
                continue;
            if (!result)
                result = candidate;
            else if (!same_or_deferred_type(*result, candidate))
                report_type_mismatch(
                    current_file_, "control result", *result, candidate, expression.span);
        }
        if (!result && undetermined)
            report(current_file_, "cannot infer with result type from control results",
                expression.span);
        else if (!result)
            result = never_type();
    }

    scope->result = result;
    handler_scopes_.pop_back();
    if (scope->closure) {
        // Forwarded requirements must participate in operation matching before
        // the function value is checked against the selected signature.
        check_handler_dispatches(scope.get());
        const auto &handler = *expression.handler;
        if (!scope->matched || !result) {
            if (valid)
                report(current_file_, "no matching single function operation for closure handler",
                    handler.span);
            return std::nullopt;
        }
        if (handler.kind == Expr::Kind::FunctionLiteral) {
            auto *outer = std::exchange(adapting_closure_, &handler);
            if (auto type = infer_expression(handler, &*scope->entry))
                scope->entry = *type;
            adapting_closure_ = outer;
        }
        for (auto effect : scope->entry->function_effects)
            require_effect(type_table_.records[effect], handler.span);
        const auto &op
            = symbols_.effect_sources.at(type_table_.records[*scope->matched].effect_declaration)
                  ->operations.front();
        CheckedEffectDispatch dispatch;
        dispatch.adapter = std::make_shared<FuncDecl>();
        auto &adapter = *dispatch.adapter;
        adapter.name = op.name;
        adapter.span = handler.span;
        adapter.parameters.resize(op.parameters.size() + 1);
        adapter.return_type.emplace();
        const auto receiver = type_table_.intern(*scope->entry);
        for (size_t i = 0; i < adapter.parameters.size(); ++i) {
            auto &p = adapter.parameters[i];
            p.name = std::format("$arg{}", i);
            p.span = handler.span;
            dispatch.body.parameter_value_types[&p]
                = i ? scope->entry->arguments[i].type_id() : receiver;
        }
        dispatch.body.checked_type_expressions[&*adapter.return_type]
            = scope->entry->arguments.front().type_id();
        dispatch.function = &adapter;
        dispatch.file = current_file_;
        dispatch.generic_parameters = scope->parameters;
        dispatch.result = type_table_.intern(*result);
        scope->checked->bindings.push_back(
            { *scope->matched, { { op.name, effect_dispatches_.size(), false, receiver } } });
        effect_dispatches_.push_back(std::move(dispatch));
    }
    return valid ? result : std::nullopt;
}

std::optional<HIRType> TypeChecker::infer_catch(const Expr &expression, const HIRType *expected)
{
    if (expression.children.size() != 1) {
        report(current_file_, "catch requires one protected expression", expression.span);
        return std::nullopt;
    }

    struct PendingClause {
        const CatchClause *syntax = nullptr;
        HIRType effect;
        const EffectDecl *declaration = nullptr;
        const InterfaceMethod *operation = nullptr;
        std::vector<GenericArgument> operation_arguments;
        std::vector<std::string> parameter_names;
        std::vector<TypeId> parameter_types;
    };

    struct DeferredClause {
        const CatchClause *syntax = nullptr;
        const EffectDecl *declaration = nullptr;
        const InterfaceMethod *operation = nullptr;
        std::vector<GenericArgument> operation_arguments;
    };

    const auto resolve_arguments = [&](const std::vector<GenericArgumentSyntax> &syntax) {
        std::vector<GenericArgument> arguments;
        arguments.reserve(syntax.size());
        for (const auto &argument : syntax) {
            if (argument.type) {
                arguments.emplace_back(type_table_.intern(
                    resolve_type_syntax(*argument.type, current_file_, current_parameters())));
            } else if (argument.expression) {
                const auto value = resolve_constant_syntax(
                    *argument.expression, current_file_, current_parameters());
                if (value)
                    arguments.emplace_back(*value);
                else
                    arguments.emplace_back(ConstantExpression { });
            } else {
                arguments.emplace_back(ConstantExpression { });
            }
        }
        return arguments;
    };

    const auto infer_clause_body
        = [&](const CatchClause &clause, const HIRType *expected_result) -> std::optional<HIRType> {
        scopes_.emplace_back();
        const auto outer = std::exchange(branch_context_, BranchContext::Runtime);
        const auto result = clause.body ? check_handler_body(*clause.body, expected_result)
            : clause.value
            ? infer_expression(*clause.value, expected_result, ExpectedTypeDiagnosticOwner::Caller)
            : std::nullopt;
        branch_context_ = outer;
        scopes_.pop_back();
        return result;
    };

    std::vector<PendingClause> pending;
    std::vector<DeferredClause> deferred;
    std::unordered_map<TypeId, std::unordered_set<std::string>> covered_operations;
    auto scope = std::make_shared<HandlerScope>();
    scope->expression = &expression;
    scope->file = current_file_;
    scope->catches_errors = !expression.catch_clauses.empty();
    scope->catch_all_errors = std::ranges::any_of(
        expression.catch_clauses, [](const auto &clause) { return clause && clause->wildcard; });
    auto &checked_scope = facts_.catch_scopes[&expression];
    if (!checked_scope)
        checked_scope = std::make_shared<CheckedCatchScope>();
    checked_scope->bindings.clear();
    checked_scope->wildcard_clause = nullptr;
    scope->checked_catch = checked_scope;
    scope->parameters = active_generic_parameters_;

    const auto append_pending = [&](const CatchClause &clause, const EffectDecl *declaration,
                                    const InterfaceMethod *operation, HIRType effect_type,
                                    std::vector<GenericArgument> operation_arguments) {
        const auto &effect_ids = symbols_.parameters.at(declaration);
        const auto &operation_ids = symbols_.parameters.at(operation);
        GenericBindings bindings;
        for (std::size_t i = 0; i < effect_ids.size(); ++i)
            bindings.bind(effect_ids[i], effect_type.arguments[i]);
        for (std::size_t i = 0; i < operation_ids.size(); ++i)
            bindings.bind(operation_ids[i], operation_arguments[i]);
        TypeSubstitution substitution(type_table_, std::move(bindings));

        PendingClause entry;
        entry.syntax = &clause;
        entry.effect = std::move(effect_type);
        entry.declaration = declaration;
        entry.operation = operation;
        entry.operation_arguments = std::move(operation_arguments);
        entry.parameter_names.reserve(operation->parameters.size());
        entry.parameter_types.reserve(operation->parameters.size());
        const auto &call = *clause.operation;
        for (std::size_t i = 0; i < operation->parameters.size(); ++i) {
            const auto &pattern = *call.children[i + 1];
            std::string binding;
            if (pattern.kind == Expr::Kind::Name && pattern.value != "_")
                binding = pattern.value;
            else if (pattern.kind != Expr::Kind::Name) {
                report(
                    current_file_, "catch operation arguments must be names or `_`", pattern.span);
                binding.clear();
            }
            entry.parameter_names.push_back(std::move(binding));
            entry.parameter_types.push_back(
                type_table_.intern(substitution.apply(type_of(operation->parameters[i].type))));
        }

        const auto effect_id = type_table_.intern(entry.effect);
        const auto operation_key = std::pair { effect_id, operation->name };
        if (!scope->caught_operations.insert(operation_key).second)
            report(current_file_,
                "duplicate catch clause for error operation `" + operation->name + "`",
                clause.span);
        covered_operations[effect_id].insert(operation->name);
        pending.push_back(std::move(entry));
    };

    bool wildcard_seen = false;
    for (const auto &clause_ptr : expression.catch_clauses) {
        if (!clause_ptr || (!clause_ptr->value && !clause_ptr->body))
            continue;
        const auto &clause = *clause_ptr;
        if (clause.wildcard) {
            if (wildcard_seen)
                report(current_file_, "catch has more than one wildcard clause", clause.span);
            wildcard_seen = true;
            continue;
        }
        if (!clause.operation || clause.operation->kind != Expr::Kind::Call
            || clause.operation->children.empty()) {
            report(current_file_, "catch clause must name an error operation call", clause.span);
            continue;
        }
        const auto &call = *clause.operation;
        const auto &callee_syntax = *call.children.front();
        const auto &callee = callee_syntax.reference();
        if (callee.kind != Expr::Kind::Selector || callee.children.empty()) {
            report(
                current_file_, "catch clause must name a qualified error operation", clause.span);
            continue;
        }
        const auto &resolved = resolve_selector(callee, current_file_);
        const auto *effect = resolved.owner_effect;
        const auto *operation = resolved.operation;
        if (effect == nullptr || operation == nullptr) {
            report(
                current_file_, "catch clause does not name a known effect operation", clause.span);
            continue;
        }
        if (!effect->declaration->is_error) {
            report(current_file_, "catch clauses can only handle error operations", clause.span);
            continue;
        }
        const bool external_error_module
            = module_key(effect->file_index) != module_key(current_file_);
        if (external_error_module && effect->declaration->is_private) {
            report(
                current_file_, "private error cannot be handled from another module", clause.span);
            continue;
        }
        if (external_error_module && operation->is_private) {
            report(current_file_, "private error operation cannot be handled from another module",
                clause.span);
            continue;
        }

        const auto &effect_ids = symbols_.parameters.at(effect->declaration);
        auto effect_arguments = resolve_arguments(callee.children.front()->generic_arguments);
        const bool infer_effect_arguments = effect_arguments.empty() && !effect_ids.empty();
        if (!infer_effect_arguments) {
            check_generic_arguments(effect_ids, effect_arguments, clause.span);
            if (effect_arguments.size() != effect_ids.size())
                continue;
        }

        const auto &operation_ids = symbols_.parameters.at(operation);
        auto operation_arguments = resolve_arguments(callee_syntax.generic_arguments);
        check_generic_arguments(operation_ids, operation_arguments, clause.span);
        if (operation_arguments.size() != operation_ids.size())
            continue;

        if (call.children.size() - 1 != operation->parameters.size()) {
            report(current_file_, "catch operation pattern has the wrong number of arguments",
                clause.span);
            continue;
        }
        if (std::ranges::any_of(operation->parameters,
                [](const Parameter &parameter) { return parameter.variadic; })) {
            report(
                current_file_, "error operations cannot have variadic parameters", operation->span);
            continue;
        }

        if (infer_effect_arguments) {
            scope->deferred_catch_operations.emplace_back(effect->declaration, operation->name);
            deferred.push_back(
                { &clause, effect->declaration, operation, std::move(operation_arguments) });
            continue;
        }

        auto effect_type = named_type(effect->declaration->name);
        effect_type.effect_declaration = symbols_.id(effect->declaration);
        effect_type.effect_kind = HIRType::EffectKind::Error;
        effect_type.arguments = std::move(effect_arguments);
        append_pending(clause, effect->declaration, operation, std::move(effect_type),
            std::move(operation_arguments));
    }

    for (const auto &[effect_id, names] : covered_operations) {
        const auto &effect_type = type_table_.records[effect_id];
        const auto *declaration = symbols_.effect_sources.at(effect_type.effect_declaration);
        if (names.size() == declaration->operations.size())
            scope->caught_errors.push_back(effect_id);
    }

    handler_scopes_.push_back(scope);
    auto protected_type = infer_expression(
        *expression.children.front(), expected, ExpectedTypeDiagnosticOwner::Caller);
    handler_scopes_.pop_back();

    for (const auto &clause : deferred) {
        std::vector<TypeId> candidates;
        const auto declaration_id = symbols_.id(clause.declaration);
        for (const auto effect_id : scope->encountered_errors) {
            const auto &effect = type_table_.records[effect_id];
            if (effect.effect_declaration == declaration_id)
                candidates.push_back(effect_id);
        }
        if (candidates.empty()) {
            report(current_file_, "cannot infer generic arguments for catch clause",
                clause.syntax->span);
            continue;
        }
        if (candidates.size() != 1) {
            report(
                current_file_, "ambiguous generic arguments for catch clause", clause.syntax->span);
            continue;
        }
        append_pending(*clause.syntax, clause.declaration, clause.operation,
            type_table_.records[candidates.front()], clause.operation_arguments);
    }

    for (const auto &[effect_id, names] : covered_operations) {
        const auto &effect_type = type_table_.records[effect_id];
        const auto *declaration = symbols_.effect_sources.at(effect_type.effect_declaration);
        if (names.size() == declaration->operations.size()
            && !std::ranges::contains(scope->caught_errors, effect_id))
            scope->caught_errors.push_back(effect_id);
    }

    if (scope->catches_errors) {
        const auto wildcard = std::ranges::find_if(expression.catch_clauses,
            [](const auto &clause) { return clause && clause->wildcard; });
        if (wildcard != expression.catch_clauses.end()) {
            for (const auto effect_id : scope->encountered_errors) {
                const auto &effect_type = type_table_.records[effect_id];
                const auto *declaration
                    = symbols_.effect_sources.at(effect_type.effect_declaration);
                for (const auto &operation : declaration->operations) {
                    const auto key = std::pair { effect_id, operation.name };
                    if (scope->caught_operations.contains(key))
                        continue;
                    PendingClause entry;
                    entry.syntax = wildcard->get();
                    entry.effect = effect_type;
                    entry.declaration = declaration;
                    entry.operation = &operation;
                    pending.push_back(std::move(entry));
                    scope->caught_operations.insert(key);
                }
            }
        }
    }

    std::optional<HIRType> result;
    if (expected)
        result = *expected;
    else if (protected_type && protected_type->kind != HIRType::Kind::Never)
        result = *protected_type;
    if (protected_type && result && protected_type->kind != HIRType::Kind::Never
        && !same_or_deferred_type(*protected_type, *result))
        report_type_mismatch(current_file_, "protected catch expression", *result, *protected_type,
            expression.children.front()->span);

    const auto wildcard_clause = std::ranges::find_if(
        expression.catch_clauses, [](const auto &clause) { return clause && clause->wildcard; });
    if (wildcard_clause != expression.catch_clauses.end()) {
        const auto clause_result
            = infer_clause_body(**wildcard_clause, result ? &*result : nullptr);
        const auto &actual = clause_result;
        if (actual && !result)
            result = *actual;
        else if (actual && result && actual->kind != HIRType::Kind::Never
            && !same_or_deferred_type(*actual, *result))
            report_type_mismatch(
                current_file_, "catch wildcard result", *result, *actual, (*wildcard_clause)->span);
        checked_scope->wildcard_clause = wildcard_clause->get();
    }

    for (auto &entry : pending) {
        const bool wildcard = entry.syntax == checked_scope->wildcard_clause;
        if (!wildcard) {
            scopes_.emplace_back();
            for (std::size_t i = 0; i < entry.parameter_names.size(); ++i) {
                const auto &name = entry.parameter_names[i];
                if (!name.empty()
                    && !scopes_.back()
                        .emplace(name, LocalBinding { .type = entry.parameter_types[i] })
                        .second)
                    report(current_file_, "duplicate catch binding `" + name + "`",
                        entry.syntax->span);
            }
            const auto clause_result
                = infer_clause_body(*entry.syntax, result ? &*result : nullptr);
            const auto &actual = clause_result;
            if (actual && !result)
                result = *actual;
            else if (actual && result && actual->kind != HIRType::Kind::Never
                && !same_or_deferred_type(*actual, *result))
                report_type_mismatch(
                    current_file_, "catch clause result", *result, *actual, entry.syntax->span);
            scopes_.pop_back();
        }

        CheckedCatchDispatch dispatch;
        dispatch.parameter_names = entry.parameter_names;
        dispatch.parameter_types = entry.parameter_types;
        dispatch.clause = entry.syntax;
        const auto dispatch_id = catch_dispatches_.size();
        catch_dispatches_.push_back(std::move(dispatch));
        checked_scope->bindings.push_back({ type_table_.intern(entry.effect), entry.operation->name,
            dispatch_id, entry.operation_arguments,
            scope->catch_all_errors
                    || std::ranges::contains(scope->caught_errors, type_table_.intern(entry.effect))
                ? HandlerBinding::Coverage::Effect
                : HandlerBinding::Coverage::Operation });
    }

    if (!result && !pending.empty())
        result = unit_type();
    if (!result)
        return std::nullopt;
    scope->result = *result;
    if (expected && !same_or_deferred_type(*result, *expected))
        report_type_mismatch(
            current_file_, "catch expression", *expected, *result, expression.span);
    return result;
}

EffectOperationUses TypeChecker::operation_uses(
    const HandlerSelection &selection, const InterfaceMethod &operation, const FuncDecl &member)
{
    const bool variadic = !operation.parameters.empty() && operation.parameters.back().variadic;
    const bool specialized
        = conditional_functions_.contains(&member) && !symbols_.parameters.at(&operation).empty();
    if (!variadic && !specialized)
        return { { } };
    EffectOperationUses result;
    const auto effect = type_table_.intern(selection.effect);
    for (auto use : selection.owner->operation_uses) {
        if (use.effect != effect || use.operation != operation.name)
            continue;
        if (!specialized)
            use.arguments.clear();
        else if (!concrete_arguments(use.arguments)) {
            defer_current_function();
            continue;
        }
        if (!std::ranges::contains(result, use))
            result.push_back(std::move(use));
    }
    return result;
}

void TypeChecker::check_handler_dispatches(const HandlerScope *scope)
{
    std::size_t index = 0;
    while (index < handler_checks_.size()) {
        const auto selection = handler_checks_[index++];
        // Nested closure checks must leave enclosing dispatches in progress alone.
        if (scope && !std::ranges::contains(selection.environment, scope, [](const auto &entry) {
                return entry.get();
            }))
            continue;
        if (!selection.owner->result || !selection.owner->entry)
            continue;
        auto saved_environment = std::exchange(handler_scopes_, selection.environment);
        auto saved_masks = std::exchange(disabled_handlers_, selection.masks);
        const auto &implementation = effect_implementations_[selection.implementation];
        auto &bindings = selection.owner->checked->bindings;
        const auto existing = std::ranges::find(
            bindings, type_table_.intern(selection.effect), &ResolvedHandlerSelection::effect);
        const bool fresh = existing == bindings.end();
        ResolvedHandlerSelection binding;
        if (!fresh)
            binding = *existing;
        binding.effect = type_table_.intern(selection.effect);
        for (const auto &operation : selection.declaration->operations) {
            const auto &member = implementation.members.at(operation.name);
            for (const auto &use : operation_uses(selection, operation, *member.declaration)) {
                const auto arity = use.arity;
                const auto operation_name
                    = arity ? std::format("{}$pack{}", operation.name, *arity) : operation.name;
                const auto existing_operation
                    = std::ranges::find_if(binding.operations, [&](const auto &entry) {
                          return entry.name == operation_name
                              && effect_dispatches_[entry.dispatch].operation_arguments
                              == use.arguments;
                      });
                const bool fresh_operation = existing_operation == binding.operations.end();
                CheckedEffectDispatch dispatch;
                if (member.declaration->is_control) {
                    const CheckedExpressions *previous = nullptr;
                    if (!fresh_operation)
                        previous = &effect_dispatches_[existing_operation->dispatch].body;
                    dispatch = std::get<0>(check_control(
                        selection, operation, member, &*selection.owner->result, previous, use));
                    if (dispatch.body.deferred_functions.contains(member.declaration)) {
                        if (!concrete_arguments(selection.arguments))
                            defer_current_function();
                        continue;
                    }
                } else {
                    dispatch.function = member.declaration;
                    dispatch.file = member.file_index;
                    dispatch.result = type_table_.intern(*selection.owner->result);
                    dispatch.body.checked_type_expressions = selection.owner->types;
                    TypeSubstitution owner_substitution(type_table_,
                        symbols_.parameters.at(implementation.syntax), selection.arguments);
                    for (auto &[syntax, type] : dispatch.body.checked_type_expressions)
                        type = owner_substitution.apply(type);
                }
                dispatch.operation_arguments = use.arguments;
                const auto &member_ids = symbols_.parameters.at(member.declaration);
                const auto offset = function_parameter_offset(*member.declaration);
                if (!member.declaration->is_control) {
                    dispatch.arguments = selection.arguments;
                    dispatch.generic_parameters = selection.owner->parameters;
                    std::optional<std::size_t> shape;
                    if (arity && use.arguments.empty())
                        shape = function_instance(*member.declaration, *arity);
                    if (!use.arguments.empty()) {
                        dispatch.arguments.insert(
                            dispatch.arguments.end(), use.arguments.begin(), use.arguments.end());
                    } else {
                        for (std::size_t p = offset; p < member_ids.size(); ++p) {
                            const auto &parameter = symbols_.generic_parameters.at(member_ids[p]);
                            if (parameter.variadic) {
                                assert(shape);
                                const auto &elements
                                    = function_instances_[*shape].bindings.packs.at(member_ids[p]);
                                dispatch.arguments.emplace_back(elements);
                            } else if (parameter.kind == GenericParameter::Kind::Type) {
                                HIRType type;
                                type.parameter = parameter.symbol;
                                dispatch.arguments.emplace_back(type_table_.intern(type));
                            } else {
                                auto value = ConstantExpression::parameter_value(parameter.symbol);
                                if (parameter.kind == GenericParameter::Kind::String)
                                    value.string_type = true;
                                else if (parameter.constant_type)
                                    value.integer_type = constant_integer_type(
                                        type_table_.records[*parameter.constant_type]);
                                dispatch.arguments.emplace_back(std::move(value));
                            }
                        }
                        for (std::size_t p = offset; p < member_ids.size(); ++p) {
                            const auto &parameter = symbols_.generic_parameters.at(member_ids[p]);
                            if (parameter.variadic)
                                continue;
                            dispatch.generic_parameters.push_back(parameter);
                            ++dispatch.operation_parameter_count;
                        }
                        if (shape) {
                            for (std::size_t p = offset; p < member_ids.size(); ++p) {
                                const auto &parameter
                                    = symbols_.generic_parameters.at(member_ids[p]);
                                if (!parameter.variadic)
                                    continue;
                                for (const auto &element :
                                    function_instances_[*shape].bindings.packs.at(member_ids[p])) {
                                    const auto symbol
                                        = type_table_.records[element.type_id()].parameter;
                                    const auto generated
                                        = std::ranges::find(function_instances_[*shape].parameters,
                                            symbol, &GenericParameter::symbol);
                                    assert(
                                        generated != function_instances_[*shape].parameters.end());
                                    dispatch.generic_parameters.push_back(*generated);
                                    ++dispatch.operation_parameter_count;
                                }
                            }
                            dispatch.function_instance = *shape;
                        }
                    }
                    if (conditional_functions_.contains(member.declaration)) {
                        if (!concrete_arguments(dispatch.arguments)) {
                            defer_current_function();
                            continue;
                        }
                        dispatch.function_instance = function_instance(
                            *member.declaration, arity.value_or(0), dispatch.arguments);
                    } else
                        dispatch.call_arguments
                            = function_instance_arguments(*member.declaration, dispatch.arguments);
                    TypeSubstitution implementation_substitution(
                        type_table_, member_ids, dispatch.arguments);
                    if (!use.arguments.empty() && member.declaration->return_type) {
                        auto &result = dispatch.body.checked_type_expressions.at(
                            &*member.declaration->return_type);
                        result = implementation_substitution.apply(result);
                    }
                    for (const auto &parameter : member.declaration->parameters) {
                        auto type = implementation_substitution.apply(
                            dispatch.body.checked_type_expressions.at(&parameter.type));
                        if (parameter.variadic) {
                            assert(arity);
                            std::vector<TypeId> elements;
                            if (is_type_pack_parameter(parameter)) {
                                const auto pack_id = signature_type(parameter.type).parameter;
                                const auto id = std::ranges::find(member_ids, pack_id);
                                if (id != member_ids.end()) {
                                    const auto argument_index
                                        = static_cast<std::size_t>(id - member_ids.begin());
                                    if (argument_index < dispatch.arguments.size()
                                        && dispatch.arguments[argument_index].is_pack())
                                        for (const auto &element :
                                            dispatch.arguments[argument_index].pack())
                                            if (element.is_type())
                                                elements.push_back(
                                                    implementation_substitution.apply(
                                                        element.type_id()));
                                }
                            } else
                                elements.assign(*arity, type);
                            dispatch.body.parameter_packs.emplace(&parameter, std::move(elements));
                        }
                        dispatch.body.parameter_value_types.emplace(&parameter, type);
                    }
                }
                if (!member.declaration->is_control) {
                    auto exposed_effects = checked_effect_bound(
                        *member.declaration, direct_effects_[member.declaration], true);
                    if (dispatch.function_instance) {
                        const auto &bounds = function_instances_[*dispatch.function_instance]
                                                 .body.inferred_function_effect_bounds;
                        if (const auto found = bounds.find(member.declaration);
                            found != bounds.end()) {
                            if (!member.declaration->uses)
                                for (const auto effect : found->second.uses)
                                    exposed_effects.uses.push_back(type_table_.records[effect]);
                        }
                    }
                    TypeSubstitution substitution(type_table_, member_ids, dispatch.arguments);
                    disabled_handlers_.emplace_back(
                        selection.owner->checked.get(), type_table_.intern(selection.effect));
                    for (const auto &effect : exposed_effects.uses)
                        require_effect(
                            substitution.apply(effect), selection.owner->expression->handler->span);
                    if (dispatch.function_instance)
                        require_operation_uses(
                            function_instances_[*dispatch.function_instance].operation_uses,
                            substitution, selection.owner->expression->handler->span);
                    else if (const auto found = inferred_operation_uses_.find(member.declaration);
                        found != inferred_operation_uses_.end())
                        require_operation_uses(found->second, substitution,
                            selection.owner->expression->handler->span);
                    disabled_handlers_.pop_back();
                }
                if (fresh_operation) {
                    TypeSubstitution substitution(type_table_, member_ids, dispatch.arguments);
                    const auto receiver
                        = substitution.apply(type_of(member.declaration->parameters.front().type));
                    const auto &entry = *selection.owner->entry;
                    const bool address
                        = receiver_needs_address(receiver, entry, selection.owner->addressable);
                    if ((address && selection.owner->read_only
                            && !resolve_alias(receiver).read_only)
                        || (!address
                            && !type_table_.implicitly_convertible(
                                type_table_.intern(entry), type_table_.intern(receiver))))
                        report_type_mismatch(selection.owner->file,
                            std::format("handler entry for `{}`", operation.name), receiver, entry,
                            selection.owner->expression->handler->span);
                    selection.owner->checked->addressed_entry
                        = selection.owner->checked->addressed_entry || address;
                    binding.operations.push_back({ operation_name, effect_dispatches_.size(),
                        address, type_table_.intern(receiver) });
                    effect_dispatches_.push_back(std::move(dispatch));
                } else {
                    effect_dispatches_[existing_operation->dispatch] = std::move(dispatch);
                }
            }
        }
        if (fresh && !binding.operations.empty())
            bindings.push_back(std::move(binding));
        else if (!fresh)
            *existing = std::move(binding);
        handler_scopes_ = std::move(saved_environment);
        disabled_handlers_ = std::move(saved_masks);
    }
}

std::optional<HIRType> TypeChecker::infer_resume(const Expr &expression)
{
    if (!handler_result_type_.has_value() || !resume_argument_type_.has_value()) {
        if (!inferring_handler_result_)
            report(
                current_file_, "resume is only valid in a control implementation", expression.span);
        return std::nullopt;
    }
    if (resume_argument_type_->kind == HIRType::Kind::Never) {
        report(current_file_, "a noreturn operation cannot be resumed", expression.span);
        for (const auto &argument : expression.children)
            infer_expression(*argument);
        return never_type();
    }
    const bool requires_argument = !is_unit_type(*resume_argument_type_);
    if (expression.children.size() != (requires_argument ? 1U : 0U)) {
        report(current_file_,
            requires_argument ? "resume requires an operation result"
                              : "resume for a unit operation takes no argument",
            expression.span);
    }
    if (!expression.children.empty()) {
        const auto actual = infer_expression(*expression.children.front(), &*resume_argument_type_,
            ExpectedTypeDiagnosticOwner::Caller);
        if (actual.has_value() && !same_or_deferred_type(*actual, *resume_argument_type_))
            report_type_mismatch(current_file_, "resume argument", *resume_argument_type_, *actual,
                expression.children.front()->span);
    }
    return *handler_result_type_;
}

std::optional<HIRType> TypeChecker::infer_name(const std::string &name, const HIRType *expected,
    const std::vector<GenericArgumentSyntax> &generic_syntax)
{
    for (auto scope = scopes_.rbegin(); scope != scopes_.rend(); ++scope) {
        const auto found = scope->find(name);
        if (found != scope->end()) {
            if (found->second.pack) {
                report(current_file_, "parameter pack requires expansion", active_span_);
                return std::nullopt;
            }
            if (found->second.state == SemanticState::Poisoned)
                return std::nullopt;
            if (found->second.type) {
                const auto scope_depth = static_cast<std::size_t>(scope.base() - scopes_.begin());
                for (auto [literal, depth] : active_closures_) {
                    if (scope_depth > depth)
                        continue;
                    auto &captures = facts_.closures[literal].captures;
                    if (!std::ranges::contains(captures, name))
                        captures.push_back(name);
                }
                return type_table_.records[*found->second.type];
            }
            return found->second.constant
                ? std::optional<HIRType> { constant_type(*found->second.constant) }
                : std::nullopt;
        }
    }
    if (const auto *function = lookup_function(name, current_file_); function) {
        const auto &declaration = *function->declaration;
        if (declaration.method_owner || function->file_index != current_file_)
            return std::nullopt;
        if (declaration.is_private && module_key(function->file_index) != module_key(current_file_))
            report(current_file_, "private function cannot be referenced from another module");
        if (declaration.external_c_abi || declaration.export_symbol)
            return c_function_type(declaration);
        if (!function_type(declaration)) {
            report(current_file_, "generic or variadic function cannot be used as a value",
                active_span_);
            return std::nullopt;
        }
        return function_type(declaration);
    }
    if (current_function_ != nullptr) {
        const auto scope = symbols_.scopes.find(current_function_);
        if (scope != symbols_.scopes.end()) {
            const auto parameter = scope->second.find(name);
            if (parameter != scope->second.end()) {
                const auto kind = symbols_.generic_parameters.find(parameter->second);
                if (kind != symbols_.generic_parameters.end()
                    && kind->second.kind != GenericParameter::Kind::Type) {
                    return type_table_.records[*kind->second.constant_type];
                }
            }
        }
    }
    if (current_file_ < imported_symbols_.size()) {
        const auto found = imported_symbols_[current_file_].find(name);
        const auto *imported = found == imported_symbols_[current_file_].end()
            ? nullptr
            : std::get_if<ImportedVariant>(&found->second.target);
        if (imported != nullptr) {
            const VariantRef reference { imported->enum_declaration, imported->variant };
            if (reference.variant->payload.has_value()) {
                report(current_file_, "variant constructor requires one payload");
                return std::nullopt;
            }
            return check_variant_call(
                reference, generic_arguments_of(generic_syntax), { }, expected);
        }
    }
    report_unresolved_name(name, active_span_);
    return std::nullopt;
}

bool TypeChecker::is_local_name(const std::string &name) const
{
    return std::ranges::any_of(scopes_, [&](const auto &scope) { return scope.contains(name); });
}

[[nodiscard]] bool TypeChecker::is_location(const Expr &expression) const
{
    if (const auto found = facts_.resolved_expressions.find(&expression);
        found != facts_.resolved_expressions.end() && found->second.constant)
        return false;
    const auto found = facts_.expression_types.find(&expression);
    if (found == facts_.expression_types.end())
        return false;
    const auto &type = type_table_.records[found->second];
    return classify_expression_category(
               expression, type.kind == HIRType::Kind::Never ? unit_type() : type, facts_)
        == HIRValueCategory::Location;
}

bool TypeChecker::is_read_only_binding(const Expr &expression) const
{
    if (expression.kind == Expr::Kind::Name)
        if (const auto *local = local_binding(expression.value))
            return local->read_only;
    if (const auto *global = lookup_global(expression))
        return global->declaration->kind == VarDecl::Kind::Let;
    return constant_location_root(expression) != nullptr;
}

bool TypeChecker::is_read_only(const Expr &expression) const
{
    return read_only_location(
        expression, type_table_,
        [&](const Expr &node) -> std::optional<TypeId> {
            const auto found = facts_.expression_types.find(&node);
            return found == facts_.expression_types.end() ? std::nullopt
                                                          : std::optional { found->second };
        },
        [&](const Expr &node) { return is_read_only_binding(node); })
        .value_or(false);
}

std::optional<HIRType> TypeChecker::conversion_target(const Expr &call) const
{
    const auto &syntax = *call.children.front();
    const auto &callee = syntax.reference();
    if (callee.kind == Expr::Kind::Name && callee.value == self_type_name
        && syntax.generic_arguments.empty() && current_function_
        && current_function_->owner_target()) {
        auto owner = type_of(*current_function_->owner_target());
        if (resolve_alias(owner).is_newtype())
            return owner;
    }
    const auto *reference = lookup_type(callee, current_file_);
    if (!reference)
        return std::nullopt;
    const auto kind = reference->declaration->kind;
    if (kind != TypeDecl::Kind::Alias && kind != TypeDecl::Kind::NewType
        && !(call.children.size() == 2
            && (kind == TypeDecl::Kind::Struct || kind == TypeDecl::Kind::Enum)))
        return std::nullopt;
    auto target = builtin_type(reference->declaration, reference->declaration->name);
    target.arguments = generic_arguments_of(syntax.generic_arguments);
    return target;
}

const TypeChecker::SelectorResolution &TypeChecker::resolve_selector(
    const Expr &expression, std::size_t file) const
{
    if (const auto found = selector_resolutions_.find(&expression);
        found != selector_resolutions_.end())
        return found->second;
    SelectorResolution result;
    if (expression.kind == Expr::Kind::Selector && expression.children.size() == 1) {
        if (const auto key = expression_symbol(expression, file)) {
            result.module_member = resolve_module_member(*key, file);
            if (result.module_member.state != ModuleMemberResolution::State::NotModule)
                return selector_resolutions_.emplace(&expression, result).first->second;
        }
        const auto &base = *expression.children.front();
        if (base.kind == Expr::Kind::Name && base.value == self_type_name && current_function_
            && current_function_->owner_target()) {
            // Self fixes the complete current owner before contextual inference runs.
            const auto target
                = facts_.checked_type_expressions.find(current_function_->owner_target());
            if (target != facts_.checked_type_expressions.end()) {
                const auto id = type_table_.resolve_alias(target->second);
                const auto &type = type_table_.records[id];
                const auto *owner = type.kind == HIRType::Kind::Named ? type_ref(type) : nullptr;
                if (owner) {
                    result.owner_type = owner;
                    if (owner->declaration->kind == TypeDecl::Kind::Enum)
                        result.self_enum = id;
                }
            }
        } else if (base.reference().kind == Expr::Kind::Name
            || base.reference().kind == Expr::Kind::Selector)
            result.owner_type = lookup_type(base, file);
        if (const auto key = expression_symbol(base, file)) {
            const auto effect = effects_.find(*key);
            if (effect != effects_.end()) {
                result.owner_effect = &effect->second;
                const auto &operations = effect->second.declaration->operations;
                const auto operation
                    = std::ranges::find(operations, expression.value, &InterfaceMethod::name);
                if (operation != operations.end())
                    result.operation = &*operation;
            }
        }
        if (result.owner_type) {
            const auto &owner = representation_decl(*result.owner_type->declaration);
            if (owner.kind == TypeDecl::Kind::Enum) {
                result.enum_type = &owner;
                result.variant = find_variant(owner, expression.value);
            }
        }
    }
    return selector_resolutions_.emplace(&expression, result).first->second;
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

std::vector<TypeChecker::SemanticMethod> TypeChecker::interface_methods(
    const HIRType &interface, const HIRType &target) const
{
    std::vector<SemanticMethod> result;
    const auto type = resolve_alias(interface);
    const auto *declaration = declaration_for(type);
    if (!declaration || declaration->kind != TypeDecl::Kind::Interface
        || declaration->parameters.size() != type.arguments.size())
        return result;
    TypeSubstitution substitution(type_table_, symbols_.parameters.at(declaration), type.arguments);
    for (const auto &syntax : declaration->interface_methods) {
        auto method = method_type(syntax);
        for (auto &parameter : method.generic_parameters)
            if (parameter.constant_type)
                parameter.constant_type = type_table_.intern(bind_self(
                    type_table_.records[substitution.apply(*parameter.constant_type)], target));
        symbols_.append_bounds(method.constraints, method.generic_parameters, type_table_);
        method.constraints.transform(
            type_table_,
            [&](TypeId term) {
                return type_table_.intern(
                    bind_self(type_table_.records[substitution.apply(term)], target));
            },
            [&](const auto &value) { return substitution.constant(value); });
        for (auto &parameter : method.parameters)
            parameter.type = bind_self(substitution.apply(parameter.type), target);
        method.return_type
            = bind_self(substitution.apply(method.return_type.value_or(unit_type())), target);
        for (auto &effect : method.uses_bounds)
            effect = bind_self(substitution.apply(effect), target);
        method.is_private = syntax.is_private;
        result.push_back(std::move(method));
    }
    return result;
}

std::vector<HIRType> TypeChecker::interface_prerequisites(
    const HIRType &interface, const HIRType &target) const
{
    std::vector<HIRType> result;
    const auto type = resolve_alias(interface);
    const auto *declaration = declaration_for(type);
    if (!declaration || declaration->kind != TypeDecl::Kind::Interface
        || declaration->parameters.size() != type.arguments.size())
        return result;
    TypeSubstitution substitution(type_table_, symbols_.parameters.at(declaration), type.arguments);
    for (const auto &embedded : declaration->embedded_interfaces)
        result.push_back(resolve_alias(bind_self(substitution.apply(type_of(embedded)), target)));
    return result;
}

std::vector<TypeId> TypeChecker::interface_bounds(
    const HIRType &subject, std::optional<std::vector<TypeId>> root) const
{
    std::vector<TypeId> result;
    if (!root) {
        root.emplace();
        for (auto b : bounds(subject.parameter).interfaces())
            root->push_back(b.interface);
    }
    std::unordered_set<TypeId> visited;
    const auto visit = [&](TypeId id, const auto &self) -> void {
        id = type_table_.resolve_alias(id);
        if (!visited.insert(id).second)
            return;
        const auto bound = type_table_.records[id];
        result.push_back(id);
        for (const auto &prerequisite : interface_prerequisites(bound, subject))
            self(type_table_.intern(prerequisite), self);
        const auto *declaration = declaration_for(bound);
        if (!declaration || bound.arguments.size() != declaration->parameters.size())
            return;
        TypeSubstitution substitution(
            type_table_, symbols_.parameters.at(declaration), bound.arguments);
        for (std::size_t i = 0; i < bound.arguments.size(); ++i) {
            const auto &p = symbols_.generic_parameters.at(symbols_.parameters.at(declaration)[i]);
            if (bound.arguments[i].is_type()
                && type_table_.equivalent(
                    bound.arguments[i].type_id(), type_table_.intern(subject)))
                for (auto b : bounds(p.symbol).interfaces())
                    self(substitution.apply(b.interface), self);
        }
    };
    for (auto term : *root)
        visit(term, visit);
    return result;
}

const ConstraintSet &TypeChecker::bounds(SymbolId symbol) const
{
    static const ConstraintSet empty;
    const auto found = symbols_.bounds.find(symbol);
    return found == symbols_.bounds.end() ? empty : found->second;
}
void TypeChecker::set_bounds(SymbolId symbol, const std::vector<TypeId> &terms)
{
    ConstraintSet group;
    auto subject = type_table_.intern(HIRType { .parameter = symbol });
    for (auto term : terms)
        group.add(Implements(subject, term), { type_table_.records[term].span }, type_table_);
    symbols_.bounds.insert_or_assign(symbol, std::move(group));
}

std::vector<TypeId> TypeChecker::checked_constraint(const ConstraintExpr &syntax) const
{
    std::vector<TypeId> result;
    result.reserve(syntax.terms.size());
    for (const auto &term : syntax.terms)
        result.push_back(facts_.checked_type_expressions.at(&term));
    return result;
}

std::vector<TypeId> TypeChecker::expand_constraint(const std::vector<TypeId> &bound) const
{
    std::vector<TypeId> result;
    std::unordered_set<SymbolId> active;
    const auto visit = [&](TypeId id, const auto &self) -> void {
        const auto &type = type_table_.records[id];
        const auto *decl = declaration_for(type);
        if (decl && decl->kind == TypeDecl::Kind::Alias && decl->underlying) {
            if (!active.insert(type.symbol).second)
                return;
            TypeSubstitution substitution(
                type_table_, symbols_.parameters.at(decl), type.arguments);
            for (const auto &term : decl->underlying->terms)
                self(substitution.apply(facts_.checked_type_expressions.at(&term)), self);
            active.erase(type.symbol);
        } else if (!std::ranges::contains(result, id))
            result.push_back(id);
    };
    for (auto term : bound)
        visit(term, visit);
    return result;
}

void TypeChecker::validate_constraint(
    const ConstraintExpr &syntax, std::size_t file, const std::vector<std::string> &parameters)
{
    for (const auto &term : syntax.terms) {
        auto type = type_of(term);
        validate_type(type, file, parameters, true);
        if (syntax.terms.size() > 1 && !interface_constraint(type))
            report(file, "interface composition requires interface operands", term.span);
    }
}

bool TypeChecker::instance_visible(const InterfaceInstance &instance) const
{
    const auto *interface = declaration_for(type_table_.records[instance.interface_type]);
    if (!interface)
        return false;
    if (interface->is_private
        && module_key(type_decl_file(*interface)) != module_key(current_file_))
        return false;
    // Interface candidates are introduced by the current module and direct imports.
    const auto definition_module = module_key(type_decl_file(*interface));
    if (definition_module == module_key(current_file_))
        return true;
    for (const auto &import : files_[current_file_].imports) {
        if (import_modules_.at(&import) == definition_module)
            return true;
    }
    return false;
}

void TypeChecker::validate_instance_headers()
{
    for (std::size_t file = 0; file < files_.size(); ++file)
        for (const auto &syntax : files_[file].instances)
            for (const auto &constraint : syntax->parameter_constraints)
                if (constraint) {
                    validate_constraint(*constraint, file, syntax->generic_parameters);
                    validate_interface_constraint(*constraint, file);
                }
    for (std::size_t i = 0; i < symbols_.instances.entries.size(); ++i) {
        const auto &instance = symbols_.instances.entries[i];
        current_file_ = instance.file_index;
        const auto interface = type_table_.records[instance.interface_type];
        const auto target = type_table_.records[instance.target_type];
        const auto *definition = declaration_for(interface);
        const auto *owner = declaration_for(target);
        validate_pack_use(interface, current_file_, instance.span);
        validate_pack_use(target, current_file_, instance.span);
        validate_type(interface, current_file_, { }, true);
        validate_type(target, current_file_, { });
        const bool supported_target = (target.kind == HIRType::Kind::Named && !target.parameter
                                          && !target.effect_declaration
                                          && (!owner || owner->kind != TypeDecl::Kind::Interface))
            || target.kind == HIRType::Kind::Pointer || target.kind == HIRType::Kind::Slice
            || target.kind == HIRType::Kind::Array || is_unit_type(target)
            || target.kind == HIRType::Kind::Tuple;
        if (!supported_target)
            report(current_file_,
                "interface instance target must be a named or supported structural type",
                instance.span);
        if (!instance.parameters.empty()) {
            // Use the empty expansion so a fixed parameter must be inferable
            // even when the instance is selected for its shortest target.
            auto contract = instance.interface_type;
            auto subject = instance.target_type;
            if (target.tuple_pack) {
                GenericBindings bindings;
                bindings.packs.try_emplace(instance.parameters.back().symbol);
                TypeSubstitution probe(type_table_, std::move(bindings));
                contract = probe.apply(contract);
                subject = probe.apply(subject);
            }
            const auto matches = symbols_.instances.find(type_table_, contract, subject);
            if (std::ranges::none_of(
                    matches, [&](const InstanceMatch &match) { return match.instance == i; }))
                report(current_file_,
                    "interface instance parameters must be determined by its interface and "
                    "target "
                    "patterns",
                    instance.span);
        }
        const bool interface_module
            = module_key(type_decl_file(*definition)) == module_key(current_file_);
        const bool target_module = owner && !core_primitive(*owner)
            && module_key(type_decl_file(*owner)) == module_key(current_file_);
        if (!interface_module && !target_module)
            report(current_file_,
                "interface instance must be declared in the interface or target type "
                "definition "
                "module",
                instance.span);
        const bool has_private_method
            = std::ranges::any_of(definition->interface_methods, &InterfaceMethod::is_private);
        const bool target_is_local_to_interface = owner && !core_primitive(*owner)
            && module_key(type_decl_file(*owner)) == module_key(type_decl_file(*definition));
        if (has_private_method && !target_is_local_to_interface)
            report(current_file_,
                "private interface methods can only be implemented for types in the interface "
                "definition module",
                instance.span);
    }
}

void TypeChecker::validate_instance_coherence()
{
    for (std::size_t i = 0; i < symbols_.instances.entries.size(); ++i) {
        const auto &instance = symbols_.instances.entries[i];
        current_file_ = instance.file_index;
        for (std::size_t j = 0; j < i; ++j)
            if (symbols_.instances.overlaps(type_table_, i, j))
                report(current_file_, "overlapping interface instances", instance.span);
    }
}

void TypeChecker::validate_instances()
{
    for (const auto &instance : symbols_.instances.entries) {
        current_file_ = instance.file_index;
        const auto interface = type_table_.records[instance.interface_type];
        const auto target = type_table_.records[instance.target_type];
        for (const auto &prerequisite : interface_prerequisites(interface, target)) {
            if (!satisfies_interface_constraint(target, prerequisite))
                report(current_file_,
                    "interface instance requires prerequisite `"
                        + type_table_.display(type_table_.intern(prerequisite)) + "` for `"
                        + type_table_.display(instance.target_type) + "`",
                    instance.span);
        }
        const auto requirements = interface_methods(interface, target);
        for (std::size_t index = 0; index < requirements.size(); ++index) {
            if (index >= instance.methods.size()
                || !function_sources_.contains(instance.methods[index])) {
                report(current_file_,
                    "interface instance is missing method `" + requirements[index].name + "`",
                    instance.span);
                continue;
            }
            const auto &function = *function_sources_.at(instance.methods[index]).declaration;
            const auto &required = requirements[index];
            const auto &function_ids = symbols_.parameters.at(&function);
            const auto method_parameter_offset = function_parameter_offset(function);
            bool valid = function.parameters.size() == required.parameters.size()
                && function_ids.size() - method_parameter_offset
                    == required.generic_parameters.size();
            GenericBindings alpha;
            for (std::size_t p = 0; valid && p < required.generic_parameters.size(); ++p) {
                const auto implementation
                    = symbols_.generic_parameters.at(function_ids[method_parameter_offset + p]);
                const auto &contract = required.generic_parameters[p];
                if (implementation.kind != contract.kind
                    || implementation.constant_type.has_value()
                        != contract.constant_type.has_value()) {
                    valid = false;
                    break;
                }
                if (implementation.kind == GenericParameter::Kind::Type) {
                    HIRType parameter;
                    parameter.parameter = contract.symbol;
                    alpha.types.emplace(implementation.symbol, type_table_.intern(parameter));
                } else {
                    auto parameter = ConstantExpression::parameter_value(contract.symbol);
                    if (contract.kind == GenericParameter::Kind::String)
                        parameter.string_type = true;
                    else if (contract.kind == GenericParameter::Kind::Integer
                        && contract.constant_type)
                        parameter.integer_type
                            = constant_integer_type(type_table_.records[*contract.constant_type]);
                    alpha.constants.emplace(implementation.symbol, std::move(parameter));
                }
            }
            TypeSubstitution alpha_substitution(type_table_, std::move(alpha));
            for (std::size_t p = 0; valid && p < required.generic_parameters.size(); ++p) {
                const auto &implementation
                    = symbols_.generic_parameters.at(function_ids[method_parameter_offset + p]);
                const auto &contract = required.generic_parameters[p];
                if (implementation.constant_type) {
                    valid = type_table_.equivalent(
                        alpha_substitution.apply(*implementation.constant_type),
                        *contract.constant_type);
                } else {
                    auto actual = bounds(implementation.symbol);
                    actual.substitute(type_table_, alpha_substitution);
                    const auto expected = [&](Implements b) {
                        return type_table_.records[b.subject].parameter == contract.symbol;
                    };
                    valid = std::ranges::all_of(actual.interfaces(), [&](Implements a) {
                        return std::ranges::any_of(
                            required.constraints.interfaces(), [&](Implements b) {
                                return expected(b)
                                    && type_table_.equivalent(a.interface, b.interface);
                            });
                    }) && std::ranges::all_of(required.constraints.interfaces(), [&](Implements b) {
                        return !expected(b)
                            || std::ranges::any_of(actual.interfaces(), [&](Implements a) {
                                   return type_table_.equivalent(a.interface, b.interface);
                               });
                    });
                }
            }
            for (std::size_t p = 0; valid && p < function.parameters.size(); ++p) {
                const auto implementation_type = type_table_.intern(
                    alpha_substitution.apply(type_of(function.parameters[p].type)));
                const auto required_type = type_table_.intern(required.parameters[p].type);
                valid = function.parameters[p].variadic == required.parameters[p].variadic
                    && type_table_.equivalent(implementation_type, required_type);
            }
            valid = valid
                && type_table_.equivalent(
                    type_table_.intern(alpha_substitution.apply(function_result_type(function))),
                    type_table_.intern(required.return_type.value_or(unit_type())));
            const auto validate_effects = [&](const std::optional<std::vector<TypeExpr>> &effects,
                                              const std::vector<HIRType> &required_bounds) {
                if (!valid || !effects)
                    return;
                for (const auto &effect : *effects) {
                    const auto implementation_bound
                        = resolve_alias(alpha_substitution.apply(type_of(effect)));
                    const bool admitted
                        = std::ranges::any_of(required_bounds, [&](const HIRType &bound) {
                              return same_type(implementation_bound, resolve_alias(bound));
                          });
                    if (!admitted) {
                        valid = false;
                        break;
                    }
                }
            };
            validate_effects(function.uses, required.uses_bounds);
            if (!valid)
                report(current_file_,
                    "interface instance method `" + function.name
                        + "` has an incompatible signature",
                    function.span);
        }
    }
}

[[nodiscard]] std::size_t TypeChecker::type_decl_file(const TypeDecl &declaration) const
{
    return type_references_.at(symbols_.id(&declaration))->file_index;
}

std::vector<TypeChecker::MethodSelection> TypeChecker::receiver_methods(
    const HIRType &input, const Expr &selector) const
{
    // A bound selects its own method even when the concrete receiver has
    // another method with the same name.
    if (template_facts_) {
        const auto found = template_facts_->resolved_expressions.find(&selector);
        if (found != template_facts_->resolved_expressions.end() && found->second.interface_call) {
            const auto &call = *found->second.interface_call;
            if (const auto *method = std::get_if<InterfaceMethodCall>(&call.dispatch)) {
                TypeSubstitution substitution(type_table_, effect_arguments_);
                const auto subject = substitution.apply(method->owner.subject);
                const auto interface = substitution.apply(method->owner.interface);
                return method_candidates(
                    type_table_.records[subject], selector.value, type_table_.records[interface]);
            }
        }
    }
    return method_candidates(input, selector.value);
}

std::optional<TypeChecker::MethodSelection> TypeChecker::type_owned_method(
    const HIRType &owner, std::string_view name) const
{
    const auto found = methods_.find(member_key(owner, name));
    if (found == methods_.end())
        return std::nullopt;
    const auto &function = *found->second.declaration;
    if (function.is_private && module_key(found->second.file_index) != module_key(current_file_))
        return std::nullopt;
    TypeSubstitution substitution(type_table_, symbols_.parameters.at(&function), owner.arguments);
    SemanticMethod signature { function.name, { }, parameter_types(function.parameters),
        function_result_type(function), { } };
    const auto &ids = symbols_.parameters.at(&function);
    for (auto index = function_parameter_offset(function); index < ids.size(); ++index)
        signature.generic_parameters.push_back(symbols_.generic_parameters.at(ids[index]));
    for (auto &parameter : signature.parameters)
        parameter.type = substitution.apply(parameter.type);
    signature.return_type = substitution.apply(function_result_type(function));
    if (function.uses)
        for (const auto &effect : *function.uses)
            signature.uses_bounds.push_back(substitution.apply(type_of(effect)));
    return MethodSelection { found->second, owner.arguments, std::move(signature), std::nullopt };
}

std::vector<TypeChecker::MethodSelection> TypeChecker::method_candidates(
    const HIRType &input, std::string_view name, std::optional<HIRType> explicit_interface) const
{
    auto target = resolve_alias(input);
    if (!explicit_interface && target.kind == HIRType::Kind::Pointer) {
        target = resolve_alias(type_table_.records[target.arguments.front().type_id()]);
    }
    const MethodCandidateKey key { .target = type_table_.intern(target),
        .interface = explicit_interface
            ? std::optional<TypeId> { resolved_type_id(*explicit_interface) }
            : std::nullopt,
        .module = module_key(current_file_),
        .name = std::string(name) };
    if (const auto found = method_candidate_cache_.find(key);
        found != method_candidate_cache_.end())
        return found->second;
    std::vector<MethodSelection> result;
    const auto finish = [&] {
        method_candidate_cache_.emplace(key, result);
        return result;
    };
    if (!explicit_interface)
        if (auto method = type_owned_method(target, name))
            result.push_back(std::move(*method));
    const auto add_requirement = [&](const HIRType &interface, const HIRType &subject) {
        const auto signatures = interface_methods(interface, subject);
        const auto *definition = declaration_for(resolve_alias(interface));
        for (std::size_t i = 0; i < signatures.size(); ++i) {
            if (signatures[i].name != name)
                continue;
            if (signatures[i].is_private && definition
                && module_key(type_decl_file(*definition)) != module_key(current_file_))
                continue;
            HIRInterfaceCall requirement { .dispatch
                = InterfaceMethodCall {
                    Implements(type_table_.intern(subject), resolved_type_id(interface)), i } };
            for (const auto &parameter : signatures[i].parameters)
                requirement.parameter_types.push_back(type_table_.intern(parameter.type));
            requirement.return_type
                = type_table_.intern(signatures[i].return_type.value_or(unit_type()));
            for (const auto &effect : signatures[i].uses_bounds)
                requirement.uses_bounds.push_back(type_table_.intern(effect));
            requirement.generic_parameters = signatures[i].generic_parameters;
            requirement.constraints = signatures[i].constraints;
            result.push_back({ { }, { }, signatures[i], std::move(requirement) });
        }
    };
    if (target.parameter != 0) {
        if (explicit_interface) {
            if (satisfies_interface_constraint(target, *explicit_interface))
                add_requirement(*explicit_interface, target);
        } else {
            for (const auto bound : interface_bounds(target))
                add_requirement(type_table_.records[bound], target);
        }
        return finish();
    }
    auto matches = symbols_.instances.find(type_table_,
        explicit_interface ? std::optional<TypeId>(type_table_.intern(*explicit_interface))
                           : std::nullopt,
        type_table_.intern(target));
    if (!explicit_interface && !same_type(input, target)) {
        auto exact = symbols_.instances.find(type_table_, std::nullopt, resolved_type_id(input));
        matches.insert(matches.end(), exact.begin(), exact.end());
    }
    std::set<std::pair<TypeId, TypeId>> available;
    if (!explicit_interface) {
        for (const auto &match : matches) {
            const auto &instance = symbols_.instances.entries[match.instance];
            if (!instance_visible(instance))
                continue;
            std::vector<SymbolId> parameters;
            parameters.reserve(instance.parameters.size());
            for (const auto &parameter : instance.parameters)
                parameters.push_back(parameter.symbol);
            TypeSubstitution substitution(type_table_, parameters, match.arguments);
            const auto subject = substitution.apply(instance.target_type);
            const auto interface = substitution.apply(instance.interface_type);
            for (const auto bound :
                interface_bounds(type_table_.records[subject], std::vector<TypeId> { interface }))
                available.emplace(bound, subject);
        }
    }
    for (const auto &match : matches) {
        const auto &instance = symbols_.instances.entries[match.instance];
        std::vector<SymbolId> parameters;
        parameters.reserve(instance.parameters.size());
        for (const auto &p : instance.parameters)
            parameters.push_back(p.symbol);
        TypeSubstitution substitution(type_table_, parameters, match.arguments);
        const bool bounds_satisfied = std::ranges::all_of(
            instance.constraints.interfaces(), [&](Implements bound) {
                return std::ranges::all_of(substitution.expand(bound), [&](Implements requirement) {
                    return satisfies_interface_constraint(type_table_.records[requirement.subject],
                        type_table_.records[requirement.interface]);
                });
            });
        if (!bounds_satisfied)
            continue;
        const auto interface = substitution.apply(instance.interface_type);
        if (explicit_interface
            && !type_table_.equivalent(interface, type_table_.intern(*explicit_interface)))
            continue;
        const auto subject = substitution.apply(instance.target_type);
        if (!explicit_interface && !available.contains({ interface, subject }))
            continue;
        const auto interface_type = type_table_.records[interface];
        const auto signatures = interface_methods(interface_type, type_table_.records[subject]);
        const auto *definition = declaration_for(resolve_alias(interface_type));
        for (std::size_t i = 0; i < signatures.size(); ++i) {
            if (signatures[i].name != name || i >= instance.methods.size())
                continue;
            if (signatures[i].is_private && definition
                && module_key(type_decl_file(*definition)) != module_key(current_file_))
                continue;
            const auto function = function_sources_.find(instance.methods[i]);
            if (function == function_sources_.end())
                continue;
            if (function->second.declaration->is_private
                && module_key(function->second.file_index) != module_key(current_file_))
                continue;
            result.push_back({ function->second, match.arguments, signatures[i], std::nullopt });
        }
    }
    return finish();
}

std::optional<std::pair<HIRType, HIRType>> TypeChecker::explicit_instance(const Expr &expression)
{
    if (expression.kind != Expr::Kind::Call || expression.children.size() != 2)
        return std::nullopt;
    // Both I(T).method() and value.f(arg).method() have this shape. Look up
    // the callee in expression scope before issuing any type diagnostics.
    const auto &callee = *expression.children.front();
    const auto *owner = lookup_type(callee, current_file_);
    if (!owner
        || (owner->declaration->kind != TypeDecl::Kind::Interface
            && owner->declaration->kind != TypeDecl::Kind::Alias))
        return std::nullopt;
    const auto interface = type_from_syntax(callee);
    const auto target = type_from_syntax(*expression.children[1]);
    if (!interface || !target)
        return std::nullopt;
    const auto &scope = current_parameters();
    TypeSubstitution substitution(type_table_, effect_arguments_);
    const auto resolved
        = resolve_alias(substitution.apply(resolve_type_syntax(*interface, current_file_, scope)));
    const auto *declaration = declaration_for(resolved);
    if (!declaration || declaration->kind != TypeDecl::Kind::Interface)
        return std::nullopt;
    const auto subject
        = resolve_alias(substitution.apply(resolve_type_syntax(*target, current_file_, scope)));
    validate_type(resolved, current_file_, { }, true);
    validate_type(subject, current_file_, { });
    return std::pair { resolved, subject };
}

std::optional<HIRType> TypeChecker::check_method_call(const Expr &call, const Expr &selector,
    const MethodSelection &method, const std::vector<const Expr *> &arguments,
    const HIRType *receiver)
{
    auto &resolved = facts_.resolved_expressions[&selector];
    resolved.function = method.function.declaration;
    resolved.interface_call = method.interface_call;
    std::vector<GenericArgument> method_arguments;
    if (const auto found = solved_method_arguments_.find(&call);
        found != solved_method_arguments_.end())
        method_arguments = found->second;
    if (method_arguments.size() != method.signature.generic_parameters.size()) {
        report(current_file_, "cannot infer method generic arguments", call.span);
        return std::nullopt;
    }
    std::vector<GenericArgument> all_arguments = method.arguments;
    all_arguments.insert(all_arguments.end(), method_arguments.begin(), method_arguments.end());
    facts_.expression_generic_arguments[&call] = all_arguments;
    if (resolved.interface_call) {
        resolved.interface_call->generic_arguments = method_arguments;
        GenericBindings requirement_bindings;
        for (std::size_t index = 0; index < resolved.interface_call->generic_parameters.size()
            && index < method_arguments.size();
            ++index)
            requirement_bindings.bind(
                resolved.interface_call->generic_parameters[index].symbol, method_arguments[index]);
        TypeSubstitution requirement_substitution(type_table_, requirement_bindings);
        for (auto &parameter : resolved.interface_call->parameter_types)
            parameter = requirement_substitution.apply(parameter);
        resolved.interface_call->return_type
            = requirement_substitution.apply(resolved.interface_call->return_type);
        for (auto &effect : resolved.interface_call->uses_bounds) {
            effect = requirement_substitution.apply(effect);
            require_effect(type_table_.records[effect], call.span);
        }
    }
    std::optional<std::pair<const Expr *, HIRType>> first;
    if (receiver) {
        if (method.signature.parameters.empty()) {
            report(current_file_, "value method call requires a first parameter", call.span);
            return std::nullopt;
        }
        const auto parameter = method.signature.parameters.front().type;
        const bool address = receiver_needs_address(
            parameter, *receiver, can_take_address(*selector.children.front()));
        if (address && is_read_only(*selector.children.front())
            && !resolve_alias(parameter).read_only)
            report(current_file_, "read-only receiver cannot supply a writable pointer",
                selector.span);
        const bool converted = !address && !same_type(*receiver, parameter)
            && convert_expression(*selector.children.front(), *receiver, parameter);
        resolved.method_base = address ? ResolvedExpression::MethodBase::Address
                                       : ResolvedExpression::MethodBase::Value;
        first = std::pair { selector.children.front().get(),
            (address || converted) ? parameter : *receiver };
    }
    if (method.function.declaration) {
        const auto &function = *method.function.declaration;
        if (current_function_ && !method.arguments.empty())
            record_generic_call_edge(*current_function_, function, method.arguments, call.span);
        auto result = check_function_call(call, function, arguments, all_arguments, first);
        require_function_effects(function, all_arguments, call);
        return result;
    }
    const auto &signature = method.signature;
    GenericBindings bindings;
    for (std::size_t index = 0; index < signature.generic_parameters.size(); ++index)
        if (index < method_arguments.size())
            bindings.bind(signature.generic_parameters[index].symbol, method_arguments[index]);
    TypeSubstitution substitution(type_table_, bindings);
    auto parameters = signature.parameters;
    for (auto &parameter : parameters)
        parameter.type = substitution.apply(parameter.type);
    for (auto &parameter : parameters) {
        if (!parameter.variadic)
            continue;
        const auto generic = std::ranges::find_if(
            signature.generic_parameters, [&](const GenericParameter &candidate) {
                return candidate.symbol == parameter.type.parameter && candidate.variadic;
            });
        if (generic == signature.generic_parameters.end())
            continue;
        const auto index = static_cast<std::size_t>(generic - signature.generic_parameters.begin());
        if (index >= method_arguments.size() || !method_arguments[index].is_pack())
            continue;
        std::vector<TypeId> elements;
        for (const auto &element : method_arguments[index].pack())
            if (element.is_type())
                elements.push_back(element.type_id());
        parameter.pack_types = std::move(elements);
    }
    check_call_arguments(call, arguments, parameters, false, first);
    std::optional<std::size_t> arity;
    if (!parameters.empty() && parameters.back().variadic) {
        const auto &elements = facts_.variadic_calls.at(&call).element_types;
        resolved.interface_call->parameter_types.pop_back();
        resolved.interface_call->parameter_types.insert(
            resolved.interface_call->parameter_types.end(), elements.begin(), elements.end());
        arity = elements.size();
        resolved.interface_call->variadic_arity = arity;
    }
    if (resolved.interface_call) {
        const auto &requirement = std::get<InterfaceMethodCall>(resolved.interface_call->dispatch);
        for (const auto &instance : symbols_.instances.entries) {
            if (declaration_for(resolve_alias(type_table_.records[instance.interface_type]))
                    != declaration_for(type_table_.records[requirement.owner.interface])
                || requirement.method >= instance.methods.size())
                continue;
            const auto found = function_sources_.find(instance.methods[requirement.method]);
            if (found == function_sources_.end())
                continue;
            const auto &function = *found->second.declaration;
            if (type_table_.records[instance.target_type].tuple_pack) {
                // A bound receiver can select this implementation only after
                // substitution determines its tuple shape.
                if (!active_generic_parameters_.empty())
                    defer_current_function();
                continue;
            }
            const auto &ids = symbols_.parameters.at(&function);
            GenericBindings bindings;
            const auto offset = function_parameter_offset(function);
            for (std::size_t i = 0; i < method_arguments.size(); ++i)
                bindings.bind(ids[offset + i], method_arguments[i]);
            TypeSolver solver(type_table_);
            solver.origins.push_back({ call.span });
            GenericBindings variables;
            for (const auto &parameter : instance.parameters) {
                if (parameter.kind == GenericParameter::Kind::Type)
                    variables.types.emplace(parameter.symbol, solver.variable());
                else
                    variables.constants.emplace(parameter.symbol, solver.constants.variable());
            }
            TypeSubstitution pattern(type_table_, variables);
            solver.equate(pattern.apply(instance.interface_type), requirement.owner.interface, 0);
            if (!TypeAnalysis(type_table_).inspect(requirement.owner.subject).dependent)
                solver.equate(pattern.apply(instance.target_type), requirement.owner.subject, 0);
            const auto solution = solver.unify();
            if (!solution.errors.empty())
                continue;
            // A generic bound can select an implementation whose body needs
            // concrete arguments. Resolve that call during frontend specialization.
            if (conditional_functions_.contains(&function) && !active_generic_parameters_.empty())
                defer_current_function();
            for (const auto &[id, variable] : variables.types) {
                const auto type = solution.resolve(variable);
                if (!TypeAnalysis(type_table_).inspect(type).inference)
                    bindings.types.emplace(id, type);
            }
            for (const auto &[id, variable] : variables.constants)
                bindings.constants.emplace(id, solution.resolve(variable));
            TypeSubstitution effects(type_table_, bindings);
            if (arity) {
                const auto shape = function_instance(function, *arity);
                require_operation_uses(
                    function_instances_[shape].operation_uses, effects, call.span);
            } else if (const auto found = inferred_operation_uses_.find(&function);
                found != inferred_operation_uses_.end()) {
                require_operation_uses(found->second, effects, call.span);
            }
        }
    }
    return substitution.apply(signature.return_type.value_or(unit_type()));
}

std::optional<HIRType> TypeChecker::infer_selector(const Expr &expression, const HIRType *expected)
{
    if (expression.children.size() != 1) {
        report(current_file_, "invalid selector expression");
        return std::nullopt;
    }
    const auto &base_syntax = *expression.children.front();
    const auto &resolved = resolve_selector(expression, current_file_);
    if (const auto *function = resolved.module_member.get<FunctionRef>(); function
        && (function->declaration->external_c_abi || function->declaration->export_symbol)) {
        if (function->declaration->is_private
            && module_key(function->file_index) != module_key(current_file_))
            report(current_file_, "private function cannot be referenced from another module");
        facts_.resolved_expressions[&expression].function = function->declaration;
        return c_function_type(*function->declaration);
    }
    if (const auto *function = resolved.module_member.get<FunctionRef>();
        function && function->file_index == current_file_) {
        if (function->declaration->is_private
            && module_key(function->file_index) != module_key(current_file_))
            report(current_file_, "private function cannot be referenced from another module");
        auto type = function_type(*function->declaration);
        if (!type) {
            report(current_file_, "generic or variadic function cannot be used as a value",
                expression.span);
            return std::nullopt;
        }
        facts_.resolved_expressions[&expression].function = function->declaration;
        return type;
    }
    if (resolved.enum_type) {
        const auto &reference = *resolved.owner_type;
        if (&base_syntax != &base_syntax.reference())
            facts_.resolved_expressions[&base_syntax].applied_reference = &base_syntax.reference();
        if (reference.declaration->is_private
            && module_key(reference.file_index) != module_key(current_file_)) {
            report(current_file_, "private type cannot be referenced from another module");
            return std::nullopt;
        }
        if (!resolved.variant) {
            report(current_file_, "unknown qualified variant");
            return std::nullopt;
        }
        facts_.resolved_expressions[&expression].variant = resolved.variant;
        enum_variant_expressions_.insert(&expression);
        if (resolved.variant->payload) {
            report(current_file_, "variant constructor requires one payload", expression.span);
            return std::nullopt;
        }
        const auto type = qualified_variant_type(resolved, base_syntax, expression, expected);
        return check_variant_call(
            { resolved.enum_type, resolved.variant }, type.arguments, { }, expected);
    }
    if (resolved.module_member.state != ModuleMemberResolution::State::NotModule) {
        report(current_file_,
            "member `" + base_syntax.value + "." + expression.value + "` cannot be used as a value",
            expression.span);
        return std::nullopt;
    }
    if (resolved.owner_type) {
        const auto owner = builtin_type(
            resolved.owner_type->declaration, resolved.owner_type->declaration->name);
        const auto found = methods_.find(member_key(owner, expression.value));
        if (found != methods_.end()) {
            if (found->second.declaration->is_private
                && module_key(found->second.file_index) != module_key(current_file_))
                report(current_file_, "private method cannot be referenced from another module",
                    expression.span);
            auto type = function_type(*found->second.declaration);
            if (!type) {
                report(current_file_, "generic or variadic method cannot be used as a value",
                    expression.span);
                return std::nullopt;
            }
            facts_.resolved_expressions[&expression].function = found->second.declaration;
            return type;
        }
        if (diagnose_test_method(owner, expression))
            return std::nullopt;
    }
    return infer_field(expression);
}

std::optional<HIRType> TypeChecker::infer_struct_literal(const Expr &expression)
{
    const auto self_owner = !expression.qualifier && expression.value == self_type_name
            && current_function_ != nullptr && bool(current_function_->owner_target())
        ? std::optional<HIRType> { type_of(*current_function_->owner_target()) }
        : std::nullopt;
    const auto type_name = self_owner.has_value() ? self_owner->name : expression.value;
    const auto *reference
        = self_owner ? type_ref(*self_owner) : lookup_type(expression, current_file_);
    if (!reference || representation_decl(*reference->declaration).kind != TypeDecl::Kind::Struct) {
        report(
            current_file_, "structure type not found: `" + expression.value + "`", expression.span);
        return std::nullopt;
    }
    auto instance = self_owner.value_or(builtin_type(reference->declaration, type_name));
    if (!self_owner)
        instance.arguments = generic_arguments_of(expression.generic_arguments);
    if (const auto found = solved_expression_types_.find(&expression);
        found != solved_expression_types_.end() && instance.arguments.empty()
        && !reference->declaration->parameters.empty())
        instance = type_table_.records[found->second];
    const auto normalized = resolve_alias(instance);
    const auto *definition = declaration_for(normalized);
    if (!definition || normalized.arguments.size() != definition->parameters.size()) {
        report(current_file_, "cannot infer structure generic arguments", expression.span);
        return std::nullopt;
    }
    facts_.resolved_expressions[&expression].type = reference->declaration;
    const auto &representation = representation_decl(*reference->declaration);
    const auto &fields = representation.fields;
    if (reference->declaration->is_private
        && module_key(reference->file_index) != module_key(current_file_)) {
        report(current_file_, "private type cannot be constructed from another module",
            expression.span);
        return std::nullopt;
    }
    validate_type(instance, current_file_, current_parameter_names());
    std::unordered_set<std::string> seen;
    if (expression.names.size() != expression.children.size()) {
        report(current_file_, "invalid structure literal", expression.span);
        return std::nullopt;
    }
    auto &resolved_fields = facts_.resolved_expressions[&expression].fields;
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
            && module_key(type_decl_file(*reference->declaration)) != module_key(current_file_)) {
            report(current_file_, "private field cannot be initialized from another module",
                expression.span);
            continue;
        }
        resolved_fields[index] = &*field;
        const auto field_type = TypeSubstitution(type_table_,
            symbols_.parameters.at(&representation_decl(*definition)), normalized.arguments)
                                    .apply(member_type(representation, field->type));
        const auto actual = infer_expression(
            *expression.children[index], &field_type, ExpectedTypeDiagnosticOwner::Caller);
        if (actual.has_value() && !same_or_deferred_type(*actual, field_type)) {
            report_type_mismatch(current_file_, std::format("structure field `{}`", name),
                field_type, *actual, expression.children[index]->span);
        }
    }
    if (seen.size() != fields.size()) {
        report(current_file_, "structure literal must initialize every field", expression.span);
    }
    return instance;
}

std::optional<HIRType> TypeChecker::infer_array_literal(const Expr &expression)
{
    if (!expression.type_expression.has_value()
        || expression.type_expression->kind != TypeExpr::Kind::Array
        || !expression.type_expression->element) {
        report(current_file_, "invalid array literal", expression.span);
        return std::nullopt;
    }
    auto element = type_of(*expression.type_expression->element);
    const auto count = ConstantExpression::integer_value(
        BigInt(static_cast<std::int64_t>(expression.children.size())));
    HIRType result;
    if (expression.type_expression->omitted_array_length) {
        result.kind = HIRType::Kind::Array;
        result.arguments.emplace_back(type_table_.intern(element));
        result.array_length = count;
    } else {
        result = type_of(*expression.type_expression);
    }
    result.span = expression.span;
    validate_type(result, current_file_, current_parameter_names());
    if (result.array_length) {
        auto source = expression.span;
        source.file_index = current_file_;
        require_constant({ BinaryConstantConstraint(
                               BinaryConstantConstraint::Kind::Equal, *result.array_length, count),
            { source } });
    }
    const auto element_type = type_table_.records[result.arguments.front().type_id()];
    for (const auto &child : expression.children) {
        const auto actual
            = infer_expression(*child, &element_type, ExpectedTypeDiagnosticOwner::Caller);
        if (actual.has_value() && !same_or_deferred_type(*actual, element_type))
            report_type_mismatch(
                current_file_, "array element", element_type, *actual, child->span);
    }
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
    const auto operation = facts_.scalar_operators.at(&expression);
    const auto kind = scalar_operator_kind(operation);
    if (kind == ScalarOperatorKind::UnaryInteger) {
        if (!(operation == ScalarOperator::Negate ? numeric_or_deferred_type(*child)
                                                  : integer_or_deferred_type(*child)))
            report(current_file_,
                "unary `" + std::string(scalar_operator_spelling(operation))
                    + "` requires a compatible numeric operand");
        return *child;
    }
    if (kind == ScalarOperatorKind::UnaryLogical) {
        if (!boolean_or_deferred_type(*child))
            report_type_mismatch(current_file_, "logical operand",
                builtin_type(bool_type_, bool_type_->name), *child, expression.span);
        return builtin_type(bool_type_, bool_type_->name);
    }
    if (expression.syntax_operator == SyntaxOperator::AddressOf) {
        const auto &operand = *expression.children.front();
        if (!can_take_address(operand)) {
            report(current_file_, "address-of requires an addressable location");
            return std::nullopt;
        }
        return type_table_
            .records[type_table_.pointer_type(type_table_.intern(*child), is_read_only(operand))];
    }
    if (expression.syntax_operator == SyntaxOperator::Dereference) {
        const auto pointer = resolve_alias(*child);
        if (pointer.kind != HIRType::Kind::Pointer) {
            report(current_file_, "dereference requires a pointer");
            return std::nullopt;
        }
        const auto &element = type_table_.records[pointer.arguments.front().type_id()];
        if (type_table_.incomplete(pointer.arguments.front().type_id()))
            report(current_file_, "cannot dereference a pointer to an unknown or void type",
                expression.span);
        return element;
    }
    report(current_file_, "unknown unary operator");
    return std::nullopt;
}

void TypeChecker::resolve_equality(const Expr &expression)
{
    const auto effective_type = [&](const Expr &operand) -> std::optional<TypeId> {
        if (const auto converted = facts_.implicit_conversions.find(&operand);
            converted != facts_.implicit_conversions.end())
            return converted->second;
        if (const auto found = facts_.expression_types.find(&operand);
            found != facts_.expression_types.end())
            return found->second;
        return std::nullopt;
    };
    const auto left = effective_type(*expression.children[0]);
    const auto right = effective_type(*expression.children[1]);
    if (!left || !right)
        return;
    const auto evidence = symbols_.instances.resolve_equality(type_table_, *left, *right);
    if (const auto *intrinsic = std::get_if<IntrinsicEquality>(&evidence)) {
        const auto &common = type_table_.records[intrinsic->common];
        convert_expression(*expression.children[0], type_table_.records[*left], common);
        convert_expression(*expression.children[1], type_table_.records[*right], common);
        return;
    }
    if (std::holds_alternative<MissingEvidence>(evidence)) {
        report(current_file_,
            "equality requires an equality-comparable type with built-in support or an "
            "explicit "
            "std/ops.Eq instance",
            expression.span);
        return;
    }
    if (TypeAnalysis(type_table_).inspect(*left).dependent
        || TypeAnalysis(type_table_).inspect(*right).dependent) {
        record_type_constraint(
            { BinaryTypeConstraint(BinaryTypeConstraint::Kind::EqualityComparable, *left, *right),
                { } },
            expression.span);
        if (symbols_.instances.equality_interface && !active_generic_parameters_.empty()) {
            for (const auto &instance : symbols_.instances.entries) {
                if (instance.methods.empty()
                    || declaration_for(type_table_.records[instance.interface_type])
                        != declaration_for(
                            type_table_.records[*symbols_.instances.equality_interface]))
                    continue;
                const auto found = function_sources_.find(instance.methods.front());
                if (found != function_sources_.end()
                    && conditional_functions_.contains(found->second.declaration)) {
                    defer_current_function();
                    break;
                }
            }
        }
        HIRInterfaceCall requirement { .dispatch = EqualityCall { } };
        requirement.parameter_types = { *left, *right };
        requirement.return_type = type_table_.intern(builtin_type(bool_type_, bool_type_->name));
        facts_.resolved_expressions[&expression].interface_call = std::move(requirement);
        return;
    }
    const auto bound = symbols_.instances.equality_bound(type_table_, *right);
    if (!bound)
        return;
    const auto candidates = method_candidates(
        type_table_.records[type_table_.resolve_alias(*left)], "eq", type_table_.records[*bound]);
    if (candidates.size() != 1) {
        report(current_file_, "equality requires a unique applicable std/ops.Eq instance",
            expression.span);
        return;
    }
    const auto &candidate = candidates.front();
    auto &resolved = facts_.resolved_expressions[&expression];
    resolved.function = candidate.function.declaration;
    resolved.interface_call = candidate.interface_call;
    facts_.expression_generic_arguments[&expression] = candidate.arguments;
    if (current_function_ && resolved.function
        && !symbols_.parameters.at(resolved.function).empty()) {
        record_generic_call_edge(
            *current_function_, *resolved.function, candidate.arguments, expression.span);
        select_function_instance(expression, *resolved.function, candidate.arguments);
    }
}

std::optional<HIRType> TypeChecker::infer_binary(ScalarOperator operation,
    const Expr &left_expression, const Expr &right_expression, SourceSpan span, bool assignment)
{
    const auto kind = scalar_operator_kind(operation);
    if (kind == ScalarOperatorKind::Equality
        && ((left_expression.kind == Expr::Kind::Null)
            != (right_expression.kind == Expr::Kind::Null))) {
        const bool left_nil = left_expression.kind == Expr::Kind::Null;
        const auto &value_expression = left_nil ? right_expression : left_expression;
        const auto &nil_expression = left_nil ? left_expression : right_expression;
        const auto value = infer_expression(value_expression);
        const auto nil = infer_expression(
            nil_expression, value ? &*value : nullptr, ExpectedTypeDiagnosticOwner::Caller);
        if (!value || !nil)
            return std::nullopt;
        if (!same_or_deferred_type(*value, *nil))
            report_type_mismatch(current_file_, "equality operand", *value, *nil, span);
        return builtin_type(bool_type_, bool_type_->name);
    }
    const auto numeric_context = [&](const HIRType &type) {
        if (kind == ScalarOperatorKind::Equality)
            return is_numeric_type(type) || is_current_type_parameter(type);
        return numeric_or_deferred_type(type);
    };
    const bool left_constant = untyped_numeric(left_expression).has_value();
    const bool right_constant = untyped_numeric(right_expression).has_value();
    std::optional<HIRType> left;
    std::optional<HIRType> right;
    const auto infer_left = [&] {
        if (!assignment)
            return infer_expression(left_expression);
        const auto saved_assignment_target = std::exchange(inferring_assignment_target_, true);
        auto result = infer_expression(left_expression);
        inferring_assignment_target_ = saved_assignment_target;
        return result;
    };
    if (left_constant && !right_constant) {
        right = infer_expression(right_expression);
        left = infer_left();
    } else {
        left = infer_left();
        const auto outer = branch_context_;
        if (kind == ScalarOperatorKind::Logical)
            branch_context_ = BranchContext::Runtime;
        right = infer_expression(right_expression,
            left.has_value() && right_constant && numeric_context(*left)
                    && kind != ScalarOperatorKind::Shift
                ? &*left
                : nullptr);
        branch_context_ = outer;
    }
    if (!left.has_value() || !right.has_value()) {
        return std::nullopt;
    }
    if (kind == ScalarOperatorKind::Logical) {
        auto boolean = builtin_type(bool_type_, bool_type_->name);
        if (left->kind != HIRType::Kind::Never && !boolean_or_deferred_type(*left))
            report_type_mismatch(
                current_file_, "logical operand", boolean, *left, left_expression.span);
        if (right->kind != HIRType::Kind::Never && !boolean_or_deferred_type(*right))
            report_type_mismatch(
                current_file_, "logical operand", boolean, *right, right_expression.span);
        return boolean;
    }
    if (kind == ScalarOperatorKind::Equality)
        return builtin_type(bool_type_, bool_type_->name);
    if (operation == ScalarOperator::Add || operation == ScalarOperator::Subtract) {
        const auto &base = type_table_.records[resolved_type_id(*left)];
        if (base.kind == HIRType::Kind::Pointer) {
            const Constraint complete { UnaryTypeConstraint(UnaryTypeConstraint::Kind::Complete,
                                            base.arguments.front().type_id()),
                { } };
            const auto valid = ConstraintEvaluator(type_table_).evaluate(complete);
            if (valid.failure()) {
                report(current_file_, "pointer arithmetic requires a complete pointee type",
                    left_expression.span);
                return std::nullopt;
            }
            if (valid.deferred())
                record_type_constraint(complete, left_expression.span);
            if (!integer_or_deferred_type(*right)) {
                report(current_file_, "pointer offset must be an integer", right_expression.span);
                return std::nullopt;
            }
            return *left;
        }
    }
    const bool shift = kind == ScalarOperatorKind::Shift;
    std::optional<HIRType> common;
    if (!shift) {
        const auto result = TypeNormalizer(type_table_)
                                .common(type_table_.intern(*left), type_table_.intern(*right));
        if (const auto *failure = std::get_if<FailedType>(&result)) {
            report(current_file_, type_table_.common_type_error(failure->cause), span);
            return std::nullopt;
        }
        if (const auto *pending = std::get_if<UnresolvedType>(&result)) {
            common = type_table_.records[pending->type];
            if (!contains_current_type_parameter(*common)) {
                report(current_file_, type_table_.common_type_error(pending->type), span);
                return std::nullopt;
            }
        } else
            common = type_table_.records[std::get<ResolvedType>(result).type];
        if (assignment) {
            const Constraint constraint {
                BinaryTypeConstraint(BinaryTypeConstraint::Kind::Convertible,
                    type_table_.intern(*common), type_table_.intern(*left)),
                { }
            };
            const auto valid = ConstraintEvaluator(type_table_).evaluate(constraint);
            if (valid.deferred())
                record_type_constraint(constraint, span);
            else if (valid.failure())
                report_type_mismatch(
                    current_file_, "compound assignment result", *left, *common, span);
        } else {
            convert_expression(left_expression, *left, *common);
        }
        convert_expression(right_expression, *right, *common);
    }
    if (kind == ScalarOperatorKind::Arithmetic) {
        const bool floating_arithmetic = operation <= ScalarOperator::Remainder;
        if (!(floating_arithmetic ? numeric_or_deferred_type(*common)
                                  : integer_or_deferred_type(*common)))
            report(current_file_,
                std::format("arithmetic requires a common {} type, got `{}`",
                    floating_arithmetic ? "numeric" : "integer",
                    type_table_.display(type_table_.intern(*common))));
        return *common;
    }
    if (kind == ScalarOperatorKind::Shift) {
        if (left->kind != HIRType::Kind::Never && !integer_or_deferred_type(*left))
            report(current_file_,
                std::format("shift operand must be an integer type, got `{}`",
                    type_table_.display(type_table_.intern(*left))),
                left_expression.span);
        if (right->kind != HIRType::Kind::Never && !integer_or_deferred_type(*right))
            report(current_file_,
                std::format("shift operand must be an integer type, got `{}`",
                    type_table_.display(type_table_.intern(*right))),
                right_expression.span);
        if (const auto count = constant_value(right_expression); count.has_value()) {
            if (const auto *integer = std::get_if<BigInt>(&*count);
                integer != nullptr && integer->is_negative())
                report(current_file_, "shift count cannot be negative");
        }
        return *left;
    }
    if (kind == ScalarOperatorKind::Ordering) {
        if (!numeric_or_deferred_type(*common))
            report(current_file_,
                std::format("ordering requires a common numeric type, got `{}`",
                    type_table_.display(type_table_.intern(*common))),
                span);
        return builtin_type(bool_type_, bool_type_->name);
    }
    report(current_file_, "unknown binary operator");
    return std::nullopt;
}

std::optional<HIRType> TypeChecker::check_conversion(const Expr &call, const HIRType &target)
{
    const auto &record = type_table_.records[resolved_type_id(target)];
    if (record.is_newtype()) {
        const auto *declaration = declaration_for(record);
        if (call.children.size() != record.fields.size() + 1) {
            report(current_file_,
                std::format("newtype `{}` requires {} field arguments, got {}", record.name,
                    record.fields.size(), call.children.size() - 1),
                call.span);
            return std::nullopt;
        }
        const bool imported = module_key(type_decl_file(*declaration)) != module_key(current_file_);
        if (imported && declaration->is_private) {
            report(
                current_file_, "private type cannot be constructed from another module", call.span);
            return std::nullopt;
        }
        auto &fields = facts_.resolved_expressions[&call].fields;
        fields.resize(record.fields.size());
        for (std::size_t index = 0; index < record.fields.size(); ++index) {
            const auto &field = type_table_.records[record.fields[index].type];
            const auto &argument = *call.children[index + 1];
            if (imported && declaration->fields[index].is_private) {
                report(current_file_, "private field cannot be initialized from another module",
                    argument.span);
                return std::nullopt;
            }
            const auto actual
                = infer_expression(argument, &field, ExpectedTypeDiagnosticOwner::Caller);
            if (actual && !same_or_deferred_type(*actual, field))
                report_type_mismatch(
                    current_file_, std::format("field {}", index), field, *actual, argument.span);
            fields[index] = &declaration->fields[index];
        }
        return target;
    }
    if (call.children.size() != 2) {
        report(current_file_, "type conversion requires one argument", call.span);
        return std::nullopt;
    }
    const auto actual = infer_expression(*call.children[1]);
    if (!actual || actual->kind == HIRType::Kind::Never || same_type(*actual, target))
        return target;
    if (const auto integer = type_table_.integer_type(resolved_type_id(target)); integer
        && integer->pointer_sized && !integer->is_signed
        && type_table_.records[resolved_type_id(*actual)].kind == HIRType::Kind::Pointer)
        return target;
    if (const auto *source_enum = find_enum(*actual); source_enum && source_enum->underlying
        && source_enum->underlying->terms.size() == 1
        && same_type(member_type(*source_enum, source_enum->underlying->terms.front()), target))
        return target;
    if ((is_numeric_type(*actual) && is_numeric_type(target))
        || (is_scalar_value(*actual, bool_type_) && is_integer_type(target)))
        return target;
    report(current_file_, "incompatible explicit conversion", call.span);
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
    if (call.children.size() == 2)
        return check_conversion(call, target);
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

    const auto pointer = type_table_.records[type_table_.pointer_type(
        target.arguments.front().type_id(), target.read_only)];
    const auto actual_pointer
        = infer_expression(*call.children[1], &pointer, ExpectedTypeDiagnosticOwner::Caller);
    const auto usize = types_.find(SymbolKey { core_module, "usize" });
    const auto expected_length = usize == types_.end()
        ? named_type("usize")
        : builtin_type(usize->second.declaration, "usize");
    const auto actual_length = infer_expression(
        *call.children[2], &expected_length, ExpectedTypeDiagnosticOwner::Caller);
    if (actual_pointer.has_value() && !same_or_deferred_type(*actual_pointer, pointer))
        report_type_mismatch(current_file_, "slice conversion pointer", pointer, *actual_pointer,
            call.children[1]->span);
    if (actual_length.has_value() && !same_or_deferred_type(*actual_length, expected_length))
        report_type_mismatch(current_file_, "slice conversion length", expected_length,
            *actual_length, call.children[2]->span);
    return target;
}

std::optional<HIRType> TypeChecker::check_effect_operation_call(const Expr &expression,
    const EffectRef &effect, std::string_view operation_name,
    const std::vector<GenericArgumentSyntax> &generic_syntax,
    const std::vector<const Expr *> &arguments)
{
    const auto &declaration = *effect.declaration;
    const auto operation
        = std::ranges::find(declaration.operations, operation_name, &InterfaceMethod::name);
    if (operation == declaration.operations.end()) {
        report(current_file_, "unknown effect operation `" + std::string(operation_name) + "`",
            expression.span);
        return std::nullopt;
    }
    if (declaration.is_private && module_key(effect.file_index) != module_key(current_file_))
        report(
            current_file_, "private effect cannot be called from another module", expression.span);
    if (operation->is_private && module_key(effect.file_index) != module_key(current_file_))
        report(current_file_, "private effect operation cannot be called from another module",
            expression.span);
    std::vector<GenericArgument> inferred;
    if (const auto found = solved_call_arguments_.find(&expression);
        found != solved_call_arguments_.end())
        inferred = found->second;
    else
        inferred = generic_arguments_of(generic_syntax);
    const auto &effect_ids = symbols_.parameters.at(&declaration);
    const auto &operation_ids = symbols_.parameters.at(&*operation);
    if (inferred.size() != effect_ids.size() + operation_ids.size()) {
        // Prefer argument errors that explain the failed inference.
        const auto before = diagnostics_.size();
        for (const auto &component : expand_call_arguments(expression, arguments)) {
            if (!component.tuple_index && !infer_expression(*component.expression))
                return std::nullopt;
        }
        if (diagnostics_.size() != before)
            return std::nullopt;
        report(
            current_file_, "cannot determine effect operation generic arguments", expression.span);
        return std::nullopt;
    }
    std::vector<GenericArgument> effect_arguments(
        inferred.begin(), inferred.begin() + static_cast<long>(effect_ids.size()));
    std::vector<GenericArgument> operation_arguments(
        inferred.begin() + static_cast<long>(effect_ids.size()), inferred.end());
    auto ids = effect_ids;
    ids.insert(ids.end(), operation_ids.begin(), operation_ids.end());
    check_generic_arguments(ids, inferred, expression.span);
    const auto &callee_syntax = *expression.children.front();
    if (callee_syntax.reference().kind == Expr::Kind::Name
            ? generic_syntax.size() > ids.size()
            : generic_syntax.size() > effect_ids.size()
                || callee_syntax.generic_arguments.size() > operation_ids.size())
        report(
            current_file_, "wrong number of effect operation generic arguments", expression.span);
    auto instantiated = named_type(declaration.name);
    instantiated.arguments = effect_arguments;
    instantiated.effect_declaration = symbols_.id(&declaration);
    instantiated.effect_kind
        = declaration.is_error ? HIRType::EffectKind::Error : HIRType::EffectKind::Ordinary;
    facts_.effect_calls[&expression] = EffectOperationCall { type_table_.intern(instantiated),
        operation->name, operation_arguments };
    GenericBindings bindings;
    for (std::size_t i = 0; i < effect_ids.size(); ++i)
        bindings.bind(effect_ids[i], effect_arguments[i]);
    for (std::size_t i = 0; i < operation_ids.size(); ++i)
        bindings.bind(operation_ids[i], operation_arguments[i]);
    TypeSubstitution substitution(type_table_, std::move(bindings));
    auto parameters = parameter_types(operation->parameters);
    for (std::size_t index = 0; index < parameters.size(); ++index) {
        auto &parameter = parameters[index];
        parameter.type = substitution.apply(parameter.type);
        if (!is_type_pack_parameter(operation->parameters[index]))
            continue;
        const auto pack = std::ranges::find_if(operation_ids,
            [&](SymbolId id) { return symbols_.generic_parameters.at(id).variadic; });
        if (pack == operation_ids.end())
            continue;
        const auto argument_index = static_cast<std::size_t>(pack - operation_ids.begin());
        if (argument_index >= operation_arguments.size()
            || !operation_arguments[argument_index].is_pack())
            continue;
        std::vector<TypeId> elements;
        for (const auto &element : operation_arguments[argument_index].pack())
            if (element.is_type())
                elements.push_back(element.type_id());
        parameter.pack_types = std::move(elements);
    }
    check_call_arguments(expression, arguments, parameters);
    if (!parameters.empty() && parameters.back().variadic) {
        const auto arity = facts_.variadic_calls.at(&expression).element_types.size();
        facts_.effect_calls[&expression].operation
            = std::format("{}$pack{}", operation->name, arity);
        require_effect(instantiated, expression.span, operation->name, arity, operation_arguments);
    } else {
        require_effect(
            instantiated, expression.span, operation->name, std::nullopt, operation_arguments);
    }
    return substitution.apply(operation_result_type(*operation));
}

std::optional<HIRType> TypeChecker::infer_call(const Expr &expression, const HIRType *expected)
{
    if (expression.children.empty()) {
        report(current_file_, "invalid call expression");
        return std::nullopt;
    }
    const auto &callee_syntax = *expression.children.front();
    const auto &callee = callee_syntax.reference();
    if (&callee != &callee_syntax)
        facts_.resolved_expressions[&callee_syntax].applied_reference = &callee;
    std::vector<const Expr *> arguments;
    for (std::size_t index = 1; index < expression.children.size(); ++index) {
        arguments.push_back(expression.children[index].get());
    }

    if (callee.kind == Expr::Kind::TypeConstructor)
        return infer_type_constructor_call(expression, callee);

    if (callee.kind == Expr::Kind::Name && callee.value == "compile_error") {
        if (branch_context_ == BranchContext::Selected)
            execute_compile_error(expression, current_file_, current_parameters());
        else
            report(current_file_, "compile_error requires a constant-evaluation context",
                expression.span);
        return never_type();
    }

    if (callee.kind == Expr::Kind::Name
        && (callee.value == "sizeof" || callee.value == "alignof")) {
        if (!callee_syntax.generic_arguments.empty() || arguments.size() != 1) {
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
            : current_parameters();
        auto resolved = resolve_type_syntax(*type_argument, current_file_, parameters);
        if (current_function_ != nullptr && bool(current_function_->owner_target()))
            resolved = bind_self(resolved, type_of(*current_function_->owner_target()));
        validate_type(resolved, current_file_,
            current_function_ == nullptr ? std::vector<std::string> { }
                                         : function_type_parameter_names(*current_function_));
        facts_.expression_generic_arguments[&expression]
            = { GenericArgument { type_table_.intern(resolved) } };
        const auto usize = types_.find(SymbolKey { core_module, "usize" });
        return usize == types_.end()
            ? std::optional<HIRType> { named_type("usize") }
            : std::optional<HIRType> { builtin_type(usize->second.declaration, "usize") };
    }

    if (callee.kind == Expr::Kind::Name && callee.value == "ptr_cast") {
        if (callee_syntax.generic_arguments.size() != 1
            || !callee_syntax.generic_arguments.front().type
            || callee_syntax.generic_arguments.front().type->kind != TypeExpr::Kind::Pointer) {
            report(current_file_, "`ptr_cast` requires one pointer target type", callee.span);
            for (const auto *argument : arguments)
                infer_expression(*argument);
            return std::nullopt;
        }
        if (arguments.size() != 1) {
            report(current_file_, "`ptr_cast` requires one pointer argument", expression.span);
            for (const auto *argument : arguments)
                infer_expression(*argument);
            return type_table_.records
                [checked_generic_arguments_.at(&callee_syntax.generic_arguments.front()).type_id()];
        }
        const auto source = infer_expression(*arguments.front());
        if (source.has_value() && resolve_alias(*source).kind != HIRType::Kind::Pointer)
            report(
                current_file_, "`ptr_cast` requires a pointer argument", arguments.front()->span);
        return type_table_.records
            [checked_generic_arguments_.at(&callee_syntax.generic_arguments.front()).type_id()];
    }

    if (callee.kind == Expr::Kind::Name && callee.value == "align_cast") {
        if (!callee_syntax.generic_arguments.empty()) {
            report(current_file_, "`align_cast` does not accept type arguments", callee.span);
            for (const auto *argument : arguments)
                infer_expression(*argument);
            return std::nullopt;
        }
        if (arguments.size() != 1) {
            report(current_file_, "`align_cast` requires one pointer argument", expression.span);
            for (const auto *argument : arguments)
                infer_expression(*argument);
            return std::nullopt;
        }
        const auto source = infer_expression(*arguments.front());
        if (!source || resolve_alias(*source).kind != HIRType::Kind::Pointer) {
            report(
                current_file_, "`align_cast` requires a pointer argument", arguments.front()->span);
            return std::nullopt;
        }
        if (!expected || resolve_alias(*expected).kind != HIRType::Kind::Pointer) {
            report(current_file_, "`align_cast` requires a pointer target type from its context",
                expression.span);
            return std::nullopt;
        }
        auto target = resolve_alias(*expected);
        const auto source_pointer = resolve_alias(*source);
        if (source_pointer.read_only && !target.read_only) {
            report(current_file_, "`align_cast` cannot remove pointer const qualification",
                expression.span);
            return std::nullopt;
        }
        return target;
    }

    const auto solved_callee = solved_expression_types_.find(&callee_syntax);
    const bool pointer_call = solved_callee != solved_expression_types_.end()
        && (resolve_alias(type_table_.records[solved_callee->second]).kind
                == HIRType::Kind::CFunction
            || resolve_alias(type_table_.records[solved_callee->second]).kind
                == HIRType::Kind::Function);
    if (pointer_call || callee.kind == Expr::Kind::FunctionLiteral || lookup_global(callee)
        || (callee.kind == Expr::Kind::Name && is_local_name(callee.value))) {
        facts_.resolved_expressions[&callee_syntax].applied_reference = nullptr;
        const auto target = infer_expression(callee_syntax);
        if (!target.has_value())
            return std::nullopt;
        const auto type = resolve_alias(*target);
        if (type.kind == HIRType::Kind::CFunction || type.kind == HIRType::Kind::Function) {
            const auto count = type.arguments.size() - 1;
            std::vector<SemanticParameter> parameters;
            parameters.reserve(count);
            for (std::size_t index = 0; index < count; ++index)
                parameters.push_back({ type_table_.records[type.arguments[index + 1].type_id()] });
            for (auto effect : type.function_effects)
                require_effect(type_table_.records[effect], expression.span);
            check_call_arguments(expression, arguments, parameters, type.c_variadic);
            facts_.resolved_expressions[&expression].indirect_call = true;
            return type_table_.records[type.arguments.front().type_id()];
        }
        const auto value_description
            = callee.kind == Expr::Kind::Name ? "value `" + callee.value + "`" : "expression";
        report(current_file_, value_description + " is not callable", callee.span);
        for (const auto *argument : arguments)
            infer_expression(*argument);
        return std::nullopt;
    }

    if (callee.kind == Expr::Kind::Name && !effect_member(callee.value)
        && current_file_ < imported_symbols_.size()) {
        const auto found = imported_symbols_[current_file_].find(callee.value);
        const auto *imported = found == imported_symbols_[current_file_].end()
            ? nullptr
            : std::get_if<ImportedVariant>(&found->second.target);
        if (imported != nullptr) {
            facts_.resolved_expressions[&callee].variant = imported->variant;
            return check_variant_call({ imported->enum_declaration, imported->variant },
                generic_arguments_of(callee_syntax.generic_arguments), arguments, expected);
        }
        const auto *operation = found == imported_symbols_[current_file_].end()
            ? nullptr
            : std::get_if<ImportedEffectOperation>(&found->second.target);
        if (operation != nullptr)
            return check_effect_operation_call(expression, operation->effect,
                operation->operation->name, callee_syntax.generic_arguments, arguments);
    }

    // A built-in operation participates only when no source declaration
    // occupies the same name in the source namespace.
    if (callee.kind == Expr::Kind::Name) {
        if (const auto *function = lookup_callee(callee, current_file_)) {
            if (function->declaration->is_control) {
                report(current_file_,
                    "control implementation is callable only through effect dispatch", callee.span);
                return std::nullopt;
            }
            if (function->declaration->is_private
                && module_key(function->file_index) != module_key(current_file_)) {
                report(current_file_, "private function cannot be called from another module");
                return std::nullopt;
            }
            facts_.resolved_expressions[&callee].function = function->declaration;
            auto generic_arguments = infer_function_arguments(expression, *function->declaration,
                arguments, generic_arguments_of(callee_syntax.generic_arguments), expected);
            if (!generic_arguments.has_value())
                return std::nullopt;
            const auto result = check_function_call(
                expression, *function->declaration, arguments, *generic_arguments);
            if (generic_arguments->size() == symbols_.parameters.at(function->declaration).size()) {
                facts_.expression_generic_arguments[&expression] = *generic_arguments;
            }
            require_function_effects(*function->declaration, *generic_arguments, expression);
            return result;
        }
    }

    if (callee.kind == Expr::Kind::Name && callee_syntax.generic_arguments.empty()
        && callee.value == "panic") {
        facts_.resolved_expressions[&callee].intrinsic = HIRIntrinsic::Panic;
        if (!check_argument_count(arguments, 0)) {
            for (const auto argument : arguments)
                infer_expression(*argument);
        }
        return never_type();
    }

    if (const auto target = conversion_target(expression)) {
        facts_.resolved_expressions[&callee].type = declaration_for(*target);
        validate_type(*target, current_file_, current_parameter_names());
        return check_conversion(expression, *target);
    }
    const auto check_instance_call
        = [&](const HIRType &interface, const HIRType &target) -> std::optional<HIRType> {
        const auto candidates = method_candidates(target, callee.value, interface);
        if (candidates.size() != 1) {
            report(current_file_,
                candidates.empty() ? "no method named `" + callee.value + "`"
                                   : "ambiguous method owner",
                callee.span);
            return std::nullopt;
        }
        return check_method_call(expression, callee, candidates.front(), arguments);
    };
    if (callee.kind == Expr::Kind::Selector && !callee.children.empty()) {
        if (const auto owner = explicit_instance(*callee.children.front())) {
            return check_instance_call(owner->first, owner->second);
        }
    }
    if (callee.kind == Expr::Kind::Selector) {
        const auto &base_syntax = *callee.children.front();
        const auto &base = base_syntax.reference();
        const auto &resolved = resolve_selector(callee, current_file_);
        if (const auto *effect = resolved.owner_effect) {
            if (&base_syntax != &base)
                facts_.resolved_expressions[&base_syntax].applied_reference = &base;
            return check_effect_operation_call(
                expression, *effect, callee.value, base_syntax.generic_arguments, arguments);
        }
        const auto make_owner = [&] {
            const auto *declaration = resolved.owner_type->declaration;
            auto type = builtin_type(declaration, declaration->name);
            type.arguments = generic_arguments_of(base_syntax.generic_arguments);
            if (base_syntax.kind == Expr::Kind::Name && base_syntax.value == self_type_name)
                return type_of(*current_function_->owner_target());
            if (type.arguments.empty()) {
                const auto solved_owner = solved_method_owner_arguments_.find(&expression);
                if (solved_owner != solved_method_owner_arguments_.end())
                    type.arguments = solved_owner->second;
            }
            return type;
        };
        if (resolved.enum_type) {
            if (&base_syntax != &base)
                facts_.resolved_expressions[&base_syntax].applied_reference = &base;
            const auto *type_ref = resolved.owner_type;
            if (type_ref->declaration->is_private
                && module_key(type_ref->file_index) != module_key(current_file_)) {
                report(current_file_, "private type cannot be referenced from another module");
                return std::nullopt;
            }
            if (const auto *variant = resolved.variant) {
                if (!variant->payload.has_value()) {
                    report(current_file_, "payloadless variant is a value and cannot be called",
                        callee.span);
                    return std::nullopt;
                }
                const auto type
                    = qualified_variant_type(resolved, base_syntax, expression, expected);
                facts_.resolved_expressions[&callee].variant = variant;
                return check_variant_call(
                    { resolved.enum_type, variant }, type.arguments, arguments, expected);
            }
            if (resolved.self_enum
                && !methods_.contains(
                    member_key(type_table_.records[*resolved.self_enum], callee.value))) {
                report(current_file_, "unknown qualified variant", callee.span);
                return std::nullopt;
            }
        }
        if (const auto *owner = resolved.owner_type) {
            if (owner->declaration->is_private
                && module_key(owner->file_index) != module_key(current_file_)) {
                report(current_file_, "private type cannot be referenced from another module",
                    base.span);
                return std::nullopt;
            }
            auto owner_type = make_owner();
            owner_type.span = base.span;
            if (owner->declaration->kind == TypeDecl::Kind::Interface) {
                validate_type(owner_type, current_file_, { }, true);
                const auto components = expand_call_arguments(expression, arguments);
                if (components.empty()) {
                    report(current_file_,
                        "interface method requires a first argument to infer the instance",
                        callee.span);
                    return std::nullopt;
                }
                const auto &first = components.front();
                auto target = first.type;
                if (!target) {
                    const auto solved = solved_expression_types_.find(first.expression);
                    if (solved != solved_expression_types_.end())
                        target = type_table_.records[solved->second];
                }
                if (!target) {
                    report(current_file_, "cannot infer interface instance from first argument",
                        first.expression->span);
                    return std::nullopt;
                }
                return check_instance_call(owner_type, *target);
            }
            const auto checkpoint = diagnostics_.checkpoint();
            validate_type(owner_type, current_file_, current_parameter_names());
            if (diagnostics_.changed_since(checkpoint))
                return std::nullopt;
            const auto method = methods_.find(member_key(owner_type, callee.value));
            if (method != methods_.end()) {
                if (method->second.declaration->is_private
                    && module_key(method->second.file_index) != module_key(current_file_)) {
                    report(current_file_, "private method cannot be called from another module",
                        expression.span);
                    return std::nullopt;
                }
                const auto selection = type_owned_method(resolve_alias(owner_type), callee.value);
                return check_method_call(expression, callee, *selection, arguments);
            }
            if (diagnose_test_method(owner_type, callee))
                return std::nullopt;
        }
        if (const auto *function = resolved.module_member.get<FunctionRef>()) {
            if (function->declaration->is_private
                && module_key(function->file_index) != module_key(current_file_)) {
                report(current_file_, "private function cannot be called from another module",
                    expression.span);
                return std::nullopt;
            }
            facts_.resolved_expressions[&callee].function = function->declaration;
            auto generic_arguments = infer_function_arguments(expression, *function->declaration,
                arguments, generic_arguments_of(callee_syntax.generic_arguments), expected);
            if (!generic_arguments.has_value())
                return std::nullopt;
            const auto result = check_function_call(
                expression, *function->declaration, arguments, *generic_arguments);
            if (generic_arguments->size() == symbols_.parameters.at(function->declaration).size())
                facts_.expression_generic_arguments[&expression] = *generic_arguments;
            require_function_effects(*function->declaration, *generic_arguments, expression);
            return result;
        }
    }
    if (callee.kind == Expr::Kind::Selector && !callee.children.empty()) {
        if (resolve_selector(callee, current_file_).module_member.state
            != ModuleMemberResolution::State::NotModule) {
            report(current_file_,
                "member `" + callee.children.front()->value + "." + callee.value
                    + "` is not callable",
                callee.span);
            return std::nullopt;
        }
        const auto receiver_checkpoint = diagnostics_.checkpoint();
        const auto receiver = infer_expression(*callee.children.front());
        if (receiver) {
            auto candidates = receiver_methods(*receiver, callee);
            if (candidates.size() > 1) {
                report(current_file_, "ambiguous method owner for `" + callee.value + "`",
                    callee.span);
                return std::nullopt;
            }
            if (candidates.size() == 1)
                return check_method_call(
                    expression, callee, candidates.front(), arguments, &*receiver);
            if (!diagnose_test_method(*receiver, callee))
                report(current_file_, "no method named `" + callee.value + "`", callee.span);
            return std::nullopt;
        }
        if (diagnostics_.changed_since(receiver_checkpoint))
            return std::nullopt;
    }
    const auto display = [](const Expr &node, const auto &self) -> std::string {
        if (node.kind == Expr::Kind::Name)
            return node.value;
        if (node.kind == Expr::Kind::Selector && node.children.size() == 1)
            return self(*node.children.front(), self) + "." + node.value;
        return "this expression";
    };
    if (callee.kind == Expr::Kind::Name)
        report_unresolved_name(callee.value, callee.span);
    else
        report(current_file_,
            "unknown function, method, or variant constructor `" + display(callee, display) + "`");
    return std::nullopt;
}

std::optional<TypeChecker::HandlerSelection> TypeChecker::select_handler(
    const HIRType &effect, SourceSpan span)
{
    const auto *declaration = effect.effect_declaration != 0
        ? symbols_.effect_sources.at(effect.effect_declaration)
        : nullptr;
    if (declaration == nullptr)
        return std::nullopt;
    for (auto &handler_scope : std::views::reverse(handler_scopes_)) {
        // A failed provider may handle any ordinary effect. Its body's
        // requirements cannot establish an unhandled effect or an outer match.
        // Error effects are handled exclusively by catch clauses.
        if (handler_scope->state == SemanticState::Poisoned && !declaration->is_error)
            return HandlerSelection { };
        if (!handler_scope->entry)
            continue;
        if (handler_scope->closure) {
            auto &context = *handler_scope;
            if (declaration->is_error || declaration->operations.size() != 1)
                continue;
            const auto &op = declaration->operations.front();
            if (!op.generic_parameters.empty()
                || (op.return_type && op.return_type->kind == TypeExpr::Kind::Never)
                || (!op.parameters.empty() && op.parameters.back().variadic))
                continue;
            TypeSubstitution sub(
                type_table_, symbols_.parameters.at(declaration), effect.arguments);
            HIRType signature;
            signature.kind = HIRType::Kind::Function;
            signature.arguments.emplace_back(
                type_table_.intern(sub.apply(operation_result_type(op))));
            for (const auto &param : op.parameters)
                signature.arguments.emplace_back(
                    type_table_.intern(sub.apply(type_of(param.type))));
            const auto &handler = *context.expression->handler;
            if (handler.kind == Expr::Kind::FunctionLiteral) {
                if (handler.function_parameters.size() != op.parameters.size())
                    continue;
                auto matches = [&](const auto &annotation, size_t index) {
                    return !annotation
                        || same_type(resolve_type_syntax(*annotation, current_file_,
                                         symbols_.scopes.at(current_function_)),
                            type_table_.records[signature.arguments[index].type_id()]);
                };
                bool valid = matches(handler.function_return_type, 0);
                for (size_t i = 0; i < op.parameters.size(); ++i)
                    valid &= matches(handler.function_parameters[i].type, i + 1);
                if (!valid)
                    continue;
            } else {
                auto callable = *context.entry;
                callable.function_effects.clear();
                if (!same_type(callable, signature))
                    continue;
                signature.function_effects = context.entry->function_effects;
            }
            auto id = type_table_.intern(effect);
            if (context.matched && *context.matched != id)
                report(current_file_, "ambiguous closure handler", handler.span);
            context.matched = id;
            context.entry = signature;
            return HandlerSelection { };
        }
        if (std::ranges::any_of(disabled_handlers_, [&](const auto &disabled) {
                return disabled.first == handler_scope->checked.get()
                    && disabled.second == type_table_.intern(effect);
            }))
            continue;
        std::optional<HandlerSelection> selected;
        for (std::size_t impl = 0; impl < effect_implementations_.size(); ++impl) {
            const auto &implementation = effect_implementations_[impl];
            auto target = type_table_.intern(resolve_alias(*handler_scope->entry));
            if (type_table_.records[target].kind == HIRType::Kind::Pointer)
                target = type_table_.records[target].arguments.front().type_id();
            auto arguments
                = match_effect_implementation(implementation, type_table_.intern(effect), target);
            if (!arguments)
                continue;
            if (selected) {
                report(current_file_, "ambiguous handler for effect `" + effect.name + "`", span);
                return HandlerSelection { };
            }
            selected = HandlerSelection { handler_scope, effect, declaration, impl,
                std::move(*arguments), handler_scopes_, disabled_handlers_ };
        }
        if (selected.has_value())
            return selected;
    }
    return std::nullopt;
}

void TypeChecker::add_catch_dispatch(
    HandlerScope &scope, const HIRType &effect, const InterfaceMethod &operation)
{
    const auto &checked = scope.checked_catch;
    if (!checked || !checked->wildcard_clause)
        return;

    const auto effect_type = resolve_alias(effect);
    const auto effect_id = type_table_.intern(effect_type);
    const auto key = std::pair { effect_id, operation.name };
    if (scope.caught_operations.contains(key))
        return;

    CheckedCatchDispatch dispatch;
    dispatch.clause = checked->wildcard_clause;

    const auto dispatch_id = catch_dispatches_.size();
    catch_dispatches_.push_back(std::move(dispatch));
    checked->bindings.push_back(
        { effect_id, operation.name, dispatch_id, { }, HandlerBinding::Coverage::Effect });
    scope.caught_operations.insert(key);
}

void TypeChecker::require_effect(const HIRType &effect, SourceSpan span,
    std::string_view operation_name, std::optional<std::size_t> arity,
    const std::vector<GenericArgument> &arguments)
{
    if (constant_context_depth_ != 0 || unevaluated_type_query_depth_ != 0)
        return;
    const auto effect_id = resolved_type_id(effect);
    if (effect.effect_declaration != 0) {
        const auto *declaration = symbols_.effect_sources.at(effect.effect_declaration);
        if (declaration->is_error) {
            const std::optional<std::string> operation = !operation_name.empty()
                ? std::optional<std::string> { operation_name }
                : std::nullopt;
            for (auto &handler_scope : std::views::reverse(handler_scopes_)) {
                if (!handler_scope->catches_errors)
                    continue;
                const bool caught = std::ranges::contains(handler_scope->caught_errors, effect_id)
                    || handler_scope->catch_all_errors
                    || (operation
                        && handler_scope->caught_operations.contains({ effect_id, *operation }));
                const bool deferred_declaration
                    = std::ranges::any_of(handler_scope->deferred_catch_operations,
                        [&](const auto &entry) { return entry.first == declaration; });
                const bool deferred = operation
                    ? std::ranges::contains(handler_scope->deferred_catch_operations,
                          std::pair { declaration, *operation })
                    : deferred_declaration && declaration->operations.size() == 1;
                if (!operation && deferred_declaration
                    && !std::ranges::contains(handler_scope->encountered_errors, effect_id))
                    handler_scope->encountered_errors.push_back(effect_id);
                if (!caught && !deferred)
                    continue;
                if (handler_scope->catch_all_errors)
                    for (const auto &operation : declaration->operations)
                        add_catch_dispatch(*handler_scope, effect, operation);
                if (!std::ranges::contains(handler_scope->encountered_errors, effect_id))
                    handler_scope->encountered_errors.push_back(effect_id);
                return;
            }
        }
    }
    const auto record_use = [&](EffectOperationUses &uses) {
        EffectOperationUse use { effect_id, std::string(operation_name), arity, arguments };
        if (!std::ranges::contains(uses, use))
            uses.push_back(std::move(use));
    };
    if (auto selected = select_handler(effect, span); selected.has_value()) {
        if (selected->owner == nullptr)
            return;
        if (arity || !arguments.empty())
            record_use(selected->owner->operation_uses);
        if (std::none_of(handler_checks_.begin(), handler_checks_.end(), [&](const auto &existing) {
                return existing.owner->checked == selected->owner->checked
                    && type_table_.intern(existing.effect) == type_table_.intern(effect)
                    && std::ranges::equal(
                        existing.environment, selected->environment, { },
                        [](const auto &scope) { return scope->checked; },
                        [](const auto &scope) { return scope->checked; })
                    && std::ranges::is_permutation(existing.masks, selected->masks);
            }))
            handler_checks_.push_back(*selected);
        return;
    }
    if (!active_closures_.empty()) {
        facts_.closures[active_closures_.back().first].effects.push_back(effect_id);
        return;
    }
    if (current_function_ != nullptr) {
        direct_effects_[current_function_].uses.insert(effect_id);
        span.file_index = current_file_;
        direct_effects_[current_function_].origins.try_emplace(effect_id, span);
        if (arity || !arguments.empty())
            record_use(direct_operation_uses_[current_function_]);
    }
}

void TypeChecker::require_operation_uses(
    const EffectOperationUses &effects, TypeSubstitution &substitution, SourceSpan span)
{
    // Requiring effects can update the caller's summary, including recursive calls.
    // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
    auto snapshot = effects;
    for (auto &use : snapshot) {
        for (auto &argument : use.arguments)
            argument = substitution.argument(argument);
        require_effect(type_table_.records[substitution.apply(use.effect)], span, use.operation,
            use.arity, use.arguments);
    }
}

void TypeChecker::require_function_effects(
    const FuncDecl &function, const std::vector<GenericArgument> &arguments, const Expr &call)
{
    if (current_function_ != nullptr)
        effect_dependencies_[current_function_].push_back(&function);
    const auto span = call.span;
    const auto &parameters = symbols_.parameters.at(&function);
    if (parameters.size() != arguments.size())
        return;
    if (const auto target = facts_.function_instances.find(&call);
        target != facts_.function_instances.end()) {
        const auto &expanded = target->second.arguments;
        const auto &instance = function_instances_[target->second.instance];
        std::vector<SymbolId> ids;
        ids.reserve(instance.parameters.size());
        for (const auto &parameter : instance.parameters)
            ids.push_back(parameter.symbol);
        TypeSubstitution substitution(type_table_, ids, expanded);
        require_operation_uses(instance.operation_uses, substitution, span);
        TypeSubstitution declared(type_table_, parameters, arguments);
        if (function.uses)
            for (const auto &effect : *function.uses)
                require_effect(declared.apply(signature_type(effect)), span);
        if (const auto found = instance.body.inferred_function_effect_bounds.find(&function);
            found != instance.body.inferred_function_effect_bounds.end()) {
            if (!function.uses)
                for (const auto effect : found->second.uses)
                    require_effect(type_table_.records[substitution.apply(effect)], span);
        }
        return;
    }
    static const EffectRequirements empty_effects;
    const auto inferred = inferred_effects_.find(&function);
    const auto &escaping_effects
        = inferred == inferred_effects_.end() ? empty_effects : inferred->second;
    const auto effects = checked_effect_bound(function, escaping_effects, false);
    TypeSubstitution substitution(type_table_, parameters, arguments);
    if (const auto found = inferred_operation_uses_.find(&function);
        found != inferred_operation_uses_.end())
        require_operation_uses(found->second, substitution, span);
    for (const auto &effect : effects.uses)
        require_effect(substitution.apply(effect), span);
}

TypeChecker::CheckedEffectBounds TypeChecker::checked_effect_bound(
    const FuncDecl &function, const EffectRequirements &escaping_effects, bool validate)
{
    CheckedEffectBounds upper_bound;
    std::unordered_set<TypeId> allowed_uses;
    if (function.uses.has_value())
        for (const auto &syntax : *function.uses) {
            auto effect = resolve_alias(type_of(syntax));
            allowed_uses.insert(type_table_.intern(effect));
            upper_bound.uses.push_back(std::move(effect));
        }
    std::vector<TypeId> ordered(escaping_effects.uses.begin(), escaping_effects.uses.end());
    std::ranges::sort(ordered);
    for (const auto effect : ordered) {
        if (!function.uses)
            upper_bound.uses.push_back(type_table_.records[effect]);
        else if (validate && !allowed_uses.contains(effect))
            report_effect_bound(function, escaping_effects, effect, upper_bound.uses,
                function.is_control ? "control handler" : "function");
    }
    return upper_bound;
}

void TypeChecker::report_effect_bound(const FuncDecl &function,
    const EffectRequirements &requirements, TypeId effect, std::span<const HIRType> bound,
    std::string_view context)
{
    const auto source = function_sources_.find(symbols_.functions.at(&function));
    auto span = function.span;
    span.file_index = source == function_sources_.end() ? current_file_ : source->second.file_index;
    const auto origin = requirements.origins.find(effect);
    if (origin != requirements.origins.end())
        span = origin->second;
    report(span.file_index,
        std::format("effect `{}` exceeds uses bound", type_table_.display(effect)), span);

    std::string uses = "uses {";
    for (std::size_t index = 0; index < bound.size(); ++index) {
        if (index)
            uses += ", ";
        uses += type_table_.display(type_table_.intern(bound[index]));
    }
    uses += '}';
    const bool global = &function == &global_initializer_;
    auto &note
        = diagnostics_.back().notes.emplace_back(span.file_index, global ? span : function.span,
            global ? std::format("global initialization must satisfy `{}`", uses)
                   : std::format("{} `{}` {} `{}`", context, function.name,
                         function.uses ? "declares" : "must satisfy", uses));
    note.severity = DiagnosticSeverity::Note;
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
    std::size_t pointer_dereferences = 0;
    while (true) {
        const auto normalized = resolve_alias(*base);
        if (normalized.kind != HIRType::Kind::Pointer)
            break;
        base = type_table_.records[normalized.arguments.front().type_id()];
        ++pointer_dereferences;
    }
    base = resolve_alias(*base);
    if (base->kind == HIRType::Kind::Array) {
        if (expression.value == "len") {
            const auto found = types_.find(SymbolKey { core_module, "usize" });
            auto result = found == types_.end() ? named_type("usize")
                                                : builtin_type(found->second.declaration, "usize");
            auto &resolved = facts_.resolved_expressions[&expression];
            resolved.property_projection = HIRPropertyProjection::ArrayLength;
            resolved.property_base_dereferences = pointer_dereferences;
            auto length = ConstantExpression::unary(ScalarOperator::None, *base->array_length);
            length.kind = ConstantExpression::Kind::Contextual;
            length.integer_type = ConstantIntegerType { 64, false, true };
            facts_.resolved_expressions[&expression].constant = substitute_constant(length, { });
            facts_.resolved_expressions[&expression].evaluate_constant_base = true;
            return result;
        }
        report(current_file_, "unknown array property `" + expression.value + "`");
        return std::nullopt;
    }
    if (base->kind == HIRType::Kind::Slice) {
        if (expression.value == "len") {
            const auto found = types_.find(SymbolKey { core_module, "usize" });
            auto &resolved = facts_.resolved_expressions[&expression];
            resolved.property_projection = HIRPropertyProjection::SliceLength;
            resolved.property_base_dereferences = pointer_dereferences;
            return found == types_.end() ? named_type("usize")
                                         : builtin_type(found->second.declaration, "usize");
        }
        if (expression.value == "ptr") {
            auto &resolved = facts_.resolved_expressions[&expression];
            resolved.property_projection = HIRPropertyProjection::SlicePointer;
            resolved.property_base_dereferences = pointer_dereferences;
            return type_table_.records[type_table_.pointer_type(
                base->arguments.front().type_id(), base->read_only)];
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
    return TypeSubstitution(type_table_, symbols_.parameters.at(structure), base->arguments)
        .apply(member_type(*structure, field->type));
}

std::optional<TypeId> TypeChecker::positional_element(const Expr &expression, const HIRType &owner)
{
    if (expression.generic_arguments.size() != 1
        || !expression.generic_arguments.front().expression)
        return std::nullopt;
    const auto &syntax = *expression.generic_arguments.front().expression;
    const auto constant = resolve_constant_syntax(syntax, current_file_, current_parameters());
    const auto integer = constant ? concrete_integer(*constant) : std::nullopt;
    const auto index = integer ? integer->to_uint64() : std::nullopt;
    const auto count = owner.is_newtype() ? owner.fields.size() : owner.arguments.size();
    if (!index || *index >= count) {
        report(current_file_,
            owner.is_newtype()
                ? "newtype index must be a nonnegative compile-time integer less than its field "
                  "count"
                : "tuple index must be a nonnegative compile-time integer less than its arity",
            syntax.span);
        return std::nullopt;
    }
    auto &resolved = facts_.resolved_expressions[&expression];
    if (owner.is_newtype()) {
        const auto *declaration = declaration_for(owner);
        const auto &field = declaration->fields[*index];
        if ((declaration->is_private || field.is_private)
            && module_key(type_decl_file(*declaration)) != module_key(current_file_)) {
            report(
                current_file_, "private field cannot be accessed from another module", syntax.span);
            return std::nullopt;
        }
        resolved.positional_field = &field;
        return owner.fields[*index].type;
    }
    resolved.tuple_index = *index;
    return owner.arguments[*index].type_id();
}

std::optional<HIRType> TypeChecker::infer_slice(const Expr &expression)
{
    const auto &source = *expression.children.front();
    const auto constant = expression_constant(source);
    const bool string = constant && !constant->is_typed()
        && constant->category() == ConstantExpression::Category::String;
    const auto string_type = type_table_.records[byte_slice_type_];
    auto base = infer_expression(source, string ? &string_type : nullptr);
    bool diverges = base && base->kind == HIRType::Kind::Never;
    for (std::size_t i = 1; i < expression.children.size(); ++i) {
        const auto bound = infer_expression(*expression.children[i]);
        if (!bound)
            return std::nullopt;
        if (!integer_or_deferred_type(*bound))
            report(current_file_, "slice bound must be an integer", expression.children[i]->span);
        diverges |= bound->kind == HIRType::Kind::Never;
    }
    if (!base)
        return std::nullopt;
    if (base->kind == HIRType::Kind::Never)
        return never_type();
    base = resolve_alias(*base);
    bool read_only = base->read_only;
    if (base->kind == HIRType::Kind::Pointer) {
        base = resolve_alias(type_table_.records[base->arguments.front().type_id()]);
        if (base->kind != HIRType::Kind::Array) {
            report(current_file_, "range slicing requires an array, array pointer, or slice",
                source.span);
            return std::nullopt;
        }
    } else if (base->kind == HIRType::Kind::Array) {
        if (!is_location(source)) {
            report(current_file_, "array slicing requires an addressable location", source.span);
            return std::nullopt;
        }
        read_only = is_read_only(source);
    }
    if (base->kind != HIRType::Kind::Array && base->kind != HIRType::Kind::Slice) {
        report(
            current_file_, "range slicing requires an array, array pointer, or slice", source.span);
        return std::nullopt;
    }
    if (diverges)
        return never_type();
    return type_table_
        .records[type_table_.slice_type(base->arguments.front().type_id(), read_only)];
}

std::optional<HIRType> TypeChecker::infer_index(const Expr &expression)
{
    if (expression.generic_arguments.size() != 1
        || !expression.generic_arguments.front().expression) {
        report(current_file_, "indexing requires one value expression", expression.span);
        return std::nullopt;
    }
    const auto &index_expression = *expression.generic_arguments.front().expression;
    auto base = infer_expression(*expression.children.front());
    const auto index = infer_expression(index_expression);
    if (!base.has_value() || !index.has_value())
        return std::nullopt;
    base = resolve_alias(*base);
    if (base->kind == HIRType::Kind::Never)
        return never_type();
    if (base->kind == HIRType::Kind::Tuple || base->is_newtype()) {
        const auto element = positional_element(expression, *base);
        return element ? std::optional<HIRType>(type_table_.records[*element]) : std::nullopt;
    }
    if ((base->kind != HIRType::Kind::Slice && base->kind != HIRType::Kind::Array)
        || base->arguments.size() != 1) {
        report(current_file_,
            std::format(
                "cannot index value of type `{}`: expected an array, slice, tuple, or newtype",
                type_table_.display(type_table_.intern(*base))),
            expression.children.front()->span);
        return std::nullopt;
    }
    if (!integer_or_deferred_type(*index))
        report(current_file_,
            base->kind == HIRType::Kind::Array ? "array index must be an integer"
                                               : "slice index must be an integer",
            index_expression.span);
    if (index->kind == HIRType::Kind::Never)
        return never_type();
    return type_table_.records[base->arguments.front().type_id()];
}

void TypeChecker::defer_current_function()
{
    conditional_functions_.insert(current_function_);
    facts_.deferred_functions.insert(current_function_);
}

bool TypeChecker::concrete_arguments(const std::vector<GenericArgument> &arguments)
{
    const auto concrete = [&](const GenericArgument &argument, const auto &self) -> bool {
        if (argument.is_pack())
            return std::ranges::all_of(argument.pack(),
                [&](const GenericArgument &element) { return self(element, self); });
        return argument.is_type() ? !TypeAnalysis(type_table_).inspect(argument.type_id()).dependent
                                  : !argument.constant().dependent();
    };
    return std::ranges::all_of(
        arguments, [&](const GenericArgument &argument) { return concrete(argument, concrete); });
}

void TypeChecker::select_function_instance(
    const Expr &call, const FuncDecl &function, const std::vector<GenericArgument> &arguments)
{
    if (arguments.size() != symbols_.parameters.at(&function).size())
        return;
    const auto pack = facts_.variadic_calls.find(&call);
    const bool variadic = pack != facts_.variadic_calls.end();
    const auto arity = variadic ? pack->second.element_types.size() : 0;
    if (!conditional_functions_.contains(&function)) {
        if (variadic)
            facts_.function_instances[&call] = { function_instance(function, arity),
                function_instance_arguments(function, arguments) };
        return;
    }
    if (concrete_arguments(arguments)) {
        facts_.function_instances[&call] = { function_instance(function, arity, arguments), { } };
    } else if (current_function_) {
        defer_current_function();
    }
}

std::optional<HIRType> TypeChecker::check_function_call(const Expr &call, const FuncDecl &function,
    const std::vector<const Expr *> &arguments,
    const std::vector<GenericArgument> &generic_arguments,
    std::optional<std::pair<const Expr *, HIRType>> implicit_first)
{
    if (generic_arguments.size() != symbols_.parameters.at(&function).size()) {
        if (!symbols_.parameters.at(&function).empty())
            report(current_file_, "wrong number of function type arguments");
    }
    GenericBindings bindings;
    const auto &parameter_ids = symbols_.parameters.at(&function);
    for (std::size_t index = 0; index < std::min(parameter_ids.size(), generic_arguments.size());
        ++index)
        bindings.bind(parameter_ids[index], generic_arguments[index]);
    auto substitution = TypeSubstitution(type_table_, bindings);
    check_generic_arguments(parameter_ids, generic_arguments, active_span_);
    std::vector<SemanticParameter> parameter_types;
    parameter_types.reserve(function.parameters.size());
    for (const auto &parameter : function.parameters) {
        auto bound = substitution.apply(signature_type(parameter.type));
        if (bool(function.owner_target())) {
            auto owner = substitution.apply(type_of(*function.owner_target()));
            bound = bind_self(bound, owner);
        }
        std::optional<std::vector<TypeId>> elements;
        if (is_type_pack_parameter(parameter)) {
            elements.emplace();
            if (const auto found = bindings.packs.find(signature_type(parameter.type).parameter);
                found != bindings.packs.end())
                for (const auto &element : found->second)
                    elements->emplace_back(element.type_id());
        }
        parameter_types.push_back({ std::move(bound), parameter.variadic, std::move(elements) });
    }
    check_call_arguments(
        call, arguments, parameter_types, function.c_variadic, std::move(implicit_first));
    select_function_instance(call, function, generic_arguments);
    auto result = substitution.apply(
        function.return_type ? signature_type(*function.return_type) : unit_type());
    if (bool(function.owner_target())) {
        auto owner = substitution.apply(type_of(*function.owner_target()));
        result = bind_self(result, owner);
    }
    return result;
}

void TypeChecker::check_call_arguments(const Expr &call, const std::vector<const Expr *> &arguments,
    const std::vector<SemanticParameter> &parameters, bool c_variadic,
    std::optional<std::pair<const Expr *, HIRType>> implicit_first)
{
    const auto components = expand_call_arguments(call, arguments);
    const std::size_t inserted = implicit_first.has_value();
    const bool variadic = !parameters.empty() && parameters.back().variadic;
    const auto fixed_count = parameters.size() - static_cast<std::size_t>(variadic);
    const auto actual_count = components.size() + inserted;
    const auto *pack_types
        = variadic && parameters.back().pack_types ? &*parameters.back().pack_types : nullptr;
    const bool pack_arity_matches = pack_types && actual_count >= fixed_count
        && pack_types->size() == actual_count - fixed_count;
    if (variadic) {
        if (actual_count < fixed_count)
            report(current_file_, "too few arguments for variadic function", call.span);
        std::vector<TypeId> elements;
        if (pack_types) {
            elements = *pack_types;
            if (actual_count >= fixed_count && !pack_arity_matches)
                report(current_file_,
                    "variadic argument count does not match the type parameter pack", call.span);
        } else if (actual_count >= fixed_count)
            elements.assign(actual_count - fixed_count, type_table_.intern(parameters.back().type));
        facts_.variadic_calls[&call] = { fixed_count, std::move(elements) };
    } else if (c_variadic) {
        if (actual_count < fixed_count)
            report(current_file_, "too few arguments for C variadic function", call.span);
    } else {
        if (actual_count != parameters.size())
            report(current_file_, "wrong number of arguments", call.span);
    }
    std::vector<CheckedCallArgument> checked_arguments;
    checked_arguments.reserve(components.size());
    for (std::size_t index = 0; index < actual_count; ++index) {
        const auto *argument
            = index < inserted ? implicit_first->first : components[index - inserted].expression;
        const auto component_index
            = index < inserted ? std::nullopt : components[index - inserted].tuple_index;
        const HIRType *parameter = index < fixed_count ? &parameters[index].type
            : variadic && !pack_types                  ? &parameters.back().type
            : pack_arity_matches ? &type_table_.records[(*pack_types)[index - fixed_count]]
                                 : nullptr;
        const auto actual = index < inserted ? std::optional<HIRType>(implicit_first->second)
            : component_index
            ? components[index - inserted].type
            : infer_expression(*argument, parameter, ExpectedTypeDiagnosticOwner::Caller);
        if (!actual)
            continue;
        CheckedCallArgument checked { argument, component_index, type_table_.intern(*actual), { },
            index < inserted ? nullptr : components[index - inserted].pack_parameter };
        if (parameter && !same_or_deferred_type(*actual, *parameter)) {
            const auto source_type = resolved_type_id(*actual);
            const auto target_type = resolved_type_id(*parameter);
            const Constraint conversion { BinaryTypeConstraint(
                                              BinaryTypeConstraint::Kind::Convertible, source_type,
                                              target_type),
                { } };
            if (const auto result = ConstraintEvaluator(type_table_).evaluate(conversion);
                component_index && !result.failure()) {
                if (result.deferred())
                    record_type_constraint(conversion, argument->span);
                checked.conversion = target_type;
            } else {
                report_type_mismatch(current_file_, std::format("argument {}", index + 1),
                    *parameter, *actual, argument->span);
            }
        } else if (!parameter && c_variadic) {
            check_c_vararg(*argument, *actual);
        }
        checked_arguments.push_back(checked);
    }
    if (inserted)
        checked_arguments.erase(checked_arguments.begin());
    if (variadic || std::ranges::any_of(call.call_argument_expansions, std::identity { }))
        facts_.call_arguments.insert_or_assign(&call, std::move(checked_arguments));
}

std::vector<TypeChecker::CallArgumentComponent> TypeChecker::expand_call_arguments(
    const Expr &call, const std::vector<const Expr *> &arguments)
{
    std::vector<CallArgumentComponent> result;
    for (std::size_t index = 0; index < arguments.size(); ++index) {
        const auto *argument = arguments[index];
        const bool expand
            = index < call.call_argument_expansions.size() && call.call_argument_expansions[index];
        if (!expand) {
            result.push_back({ argument, std::nullopt, std::nullopt });
            continue;
        }
        if (const auto *pack = runtime_pack(*argument)) {
            const auto &elements = facts_.parameter_packs.at(pack);
            for (std::size_t element = 0; element < elements.size(); ++element)
                result.push_back(
                    { argument, element, type_table_.records[elements[element]], pack });
            continue;
        }
        const auto type = infer_expression(*argument);
        if (!type)
            continue;
        const auto tuple = resolve_alias(*type);
        if (tuple.kind != HIRType::Kind::Tuple) {
            report(current_file_, "argument expansion requires a parameter pack or tuple value",
                argument->span);
            continue;
        }
        for (std::size_t element = 0; element < tuple.arguments.size(); ++element)
            result.push_back(
                { argument, element, type_table_.records[tuple.arguments[element].type_id()] });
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

HIRType TypeChecker::qualified_variant_type(const SelectorResolution &resolved, const Expr &base,
    const Expr &expression, const HIRType *expected) const
{
    if (resolved.self_enum)
        return type_table_.records[*resolved.self_enum];
    if (base.generic_arguments.empty()) {
        if (expected && find_enum(*expected) == resolved.enum_type)
            return resolve_alias(*expected);
        if (const auto solved = solved_expression_types_.find(&expression);
            solved != solved_expression_types_.end())
            return type_table_.records[solved->second];
    }
    const auto *declaration = resolved.owner_type->declaration;
    auto owner = builtin_type(declaration, declaration->name);
    owner.arguments = generic_arguments_of(base.generic_arguments);
    return resolve_alias(owner);
}

std::optional<HIRType> TypeChecker::check_variant_call(const VariantRef &reference,
    const std::vector<GenericArgument> &generic_arguments,
    const std::vector<const Expr *> &arguments, const HIRType *expected)
{
    const auto &variant = *reference.variant;
    const auto &declaration = *reference.enum_declaration;
    std::vector<GenericArgument> resolved_arguments = generic_arguments;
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
        || std::ranges::any_of(resolved_arguments, [&](const GenericArgument &generic) {
               if (!generic.is_type())
                   return false;
               const auto id = generic.type_id();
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
    check_generic_arguments(symbols_.parameters.at(&declaration), resolved_arguments, active_span_);
    if (variant.payload.has_value()) {
        if (arguments.size() != 1) {
            report(current_file_, "variant constructor requires one payload");
        } else {
            const auto payload_type
                = substitute_payload(enum_type, member_type(declaration, *variant.payload));
            const auto actual = infer_expression(
                *arguments.front(), &payload_type, ExpectedTypeDiagnosticOwner::Caller);
            if (actual.has_value() && !same_or_deferred_type(*actual, payload_type))
                report_type_mismatch(current_file_, "variant payload", payload_type, *actual,
                    arguments.front()->span);
        }
    } else if (!arguments.empty()) {
        report(current_file_, "variant constructor does not accept a payload");
    }
    return enum_type;
}

[[nodiscard]] const TypeDecl *TypeChecker::find_structure(const HIRType &type) const
{
    const auto *reference = type_ref(type);
    if (reference == nullptr
        || representation_decl(*reference->declaration).kind != TypeDecl::Kind::Struct) {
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
        || representation_decl(*reference->declaration).kind != TypeDecl::Kind::Enum) {
        return nullptr;
    }
    return &representation_decl(*reference->declaration);
}

const VariantDecl *TypeChecker::find_variant(const TypeDecl &enum_type, std::string_view name)
{
    const auto found = std::find_if(enum_type.variants.begin(), enum_type.variants.end(),
        [&](const auto &variant) { return variant.name == name; });
    return found == enum_type.variants.end() ? nullptr : &*found;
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
    return TypeSubstitution(type_table_, parameters, normalized.arguments).apply(payload);
}

std::optional<std::vector<GenericArgument>> TypeChecker::infer_function_arguments(const Expr &call,
    const FuncDecl &function, const std::vector<const Expr *> &arguments,
    const std::vector<GenericArgument> &explicit_arguments, const HIRType *expected)
{
    if (!call.children.front()->generic_arguments.empty()) {
        auto normalized
            = normalize_function_generic_arguments(function, explicit_arguments, call.span);
        if (!normalized)
            return std::nullopt;
        const auto checkpoint = diagnostics_.checkpoint();
        for (const auto &argument : explicit_arguments)
            if (argument.is_type())
                validate_type(type_table_.records[argument.type_id()], current_file_,
                    current_function_ == nullptr
                        ? std::vector<std::string> { }
                        : function_type_parameter_names(*current_function_));
        if (diagnostics_.changed_since(checkpoint))
            return std::nullopt;
        if (normalized->size() == symbols_.parameters.at(&function).size()) {
            for (auto &argument : *normalized) {
                if (!argument.is_type())
                    continue;
                auto resolved = type_table_.records[argument.type_id()];
                normalize_type_identity(resolved);
                argument = GenericArgument { type_table_.intern(resolved) };
            }
            return normalized;
        }
    }
    if (symbols_.parameters.at(&function).empty())
        return std::vector<GenericArgument> { };
    if (const auto found = solved_call_arguments_.find(&call);
        found != solved_call_arguments_.end())
        return found->second;

    const auto before = diagnostics_.size();
    std::unordered_map<const Expr *, TypeId> checked;
    for (const auto *argument : arguments)
        if (const auto type = infer_expression(*argument)) {
            checked.emplace(argument, type_table_.intern(*type));
        }
    if (diagnostics_.size() != before)
        return std::nullopt;
    ExpressionConstraints constraints { *this, std::move(checked) };
    const auto errors = constraints.solve(call, expected);
    if (constraints.deferred() || diagnostics_.size() != before)
        return std::nullopt;
    if (!errors.empty()) {
        diagnostics_.push_back(errors.front());
        return std::nullopt;
    }
    if (const auto found = solved_call_arguments_.find(&call);
        found != solved_call_arguments_.end())
        return found->second;
    report(current_file_, "cannot infer function type arguments", call.span);
    return std::nullopt;
}

[[nodiscard]] HIRType TypeChecker::bind_self(const HIRType &type, const HIRType &owner) const
{
    std::vector<SymbolId> pending;
    const auto *parameters = &self_parameters_;
    if (binding_syntax_) {
        // Scopes can still change while instance headers are being bound.
        for (const auto &[declaration, scope] : symbols_.scopes)
            if (const auto self = scope.find(self_type_name); self != scope.end())
                pending.push_back(self->second);
        parameters = &pending;
    }
    return TypeSubstitution(type_table_, *parameters, type_table_.intern(owner)).apply(type);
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
    }
}

[[nodiscard]] HIRType TypeChecker::resolve_alias(const HIRType &type) const
{
    return type_table_.records[resolved_type_id(type)];
}

TypeId TypeChecker::resolved_type_id(const HIRType &type) const
{
    TypeId id;
    if (type.kind == HIRType::Kind::Named && !type.symbol && !type.parameter
        && !type.effect_declaration) {
        auto bound = type;
        normalize_type_identity(bound);
        id = type_table_.intern(bound);
    } else {
        id = type_table_.intern(type);
    }
    type_table_.complete_instance(id);
    return type_table_.resolve_alias(id);
}

[[nodiscard]] bool TypeChecker::same_type(const HIRType &left, const HIRType &right) const
{
    // Never coerces at checked expression boundaries; it is not type equality.
    if (left.kind == HIRType::Kind::Never || right.kind == HIRType::Kind::Never)
        return true;
    const auto a = resolved_type_id(left);
    const auto b = resolved_type_id(right);
    return type_table_.equivalent(a, b);
}

[[nodiscard]] bool TypeChecker::equivalent_type(const HIRType &left, const HIRType &right) const
{
    return type_table_.equivalent(resolved_type_id(left), resolved_type_id(right));
}

[[nodiscard]] bool TypeChecker::contains_current_type_parameter(const HIRType &type) const
{
    if (current_function_ == nullptr || symbols_.parameters.at(current_function_).empty())
        return false;
    std::vector<SymbolId> parameters;
    parameters.reserve(active_generic_parameters_.size());
    for (const auto &parameter : active_generic_parameters_)
        parameters.push_back(parameter.symbol);
    if ((type.parameter != 0 && std::ranges::find(parameters, type.parameter) != parameters.end())
        || (type.array_length && type.array_length->dependent()))
        return true;
    std::unordered_set<TypeId> visited;
    const auto contains = [&](TypeId id, const auto &self) -> bool {
        if (id >= type_table_.records.size() || !visited.insert(id).second)
            return false;
        const auto &record = type_table_.records[id];
        if (record.array_length && record.array_length->dependent())
            return true;
        if (record.parameter != 0
            && std::ranges::find(parameters, record.parameter) != parameters.end())
            return true;
        return std::ranges::any_of(record.arguments, [&](const GenericArgument &argument) {
            return argument.is_type() ? self(argument.type_id(), self)
                                      : argument.constant().dependent();
        });
    };
    return std::ranges::any_of(type.arguments, [&](const GenericArgument &argument) {
        return argument.is_type() ? contains(argument.type_id(), contains)
                                  : argument.constant().dependent();
    });
}

bool TypeChecker::convert_expression(
    const Expr &expression, const HIRType &source, const HIRType &target)
{
    if (same_type(source, target))
        return true;
    const auto from = resolved_type_id(source);
    const auto to = resolved_type_id(target);
    const Constraint constraint {
        BinaryTypeConstraint(BinaryTypeConstraint::Kind::Convertible, from, to), { }
    };
    const auto valid = ConstraintEvaluator(type_table_).evaluate(constraint);
    if (valid.failure())
        return false;
    if (valid.deferred())
        record_type_constraint(constraint, active_span_);
    // A surrounding context may widen an already converted expression further.
    facts_.implicit_conversion_sources.try_emplace(&expression, from);
    facts_.implicit_conversions.insert_or_assign(&expression, to);
    facts_.expression_types.insert_or_assign(&expression, to);
    return true;
}

[[nodiscard]] bool TypeChecker::same_or_deferred_type(const HIRType &left, const HIRType &right)
{
    const Constraint constraint { BinaryTypeConstraint(BinaryTypeConstraint::Kind::Equal,
                                      type_table_.intern(left), type_table_.intern(right)),
        { } };
    if (const auto result = ConstraintEvaluator(type_table_).evaluate(constraint);
        !result.deferred())
        return result.satisfied();
    record_type_constraint(constraint, active_span_);
    return true;
}

[[nodiscard]] bool TypeChecker::is_current_type_parameter(const HIRType &type) const
{
    const auto normalized = resolve_alias(type);
    if (normalized.kind != HIRType::Kind::Named || normalized.parameter == 0
        || !normalized.arguments.empty() || current_function_ == nullptr)
        return false;
    std::vector<SymbolId> parameters;
    parameters.reserve(active_generic_parameters_.size());
    for (const auto &parameter : active_generic_parameters_)
        parameters.push_back(parameter.symbol);
    return std::ranges::find(parameters, normalized.parameter) != parameters.end();
}

bool TypeChecker::is_numeric_type(const HIRType &type)
{
    return is_integer_type(type) || type_table_.float_type(type_table_.intern(type)).has_value();
}

bool TypeChecker::numeric_or_deferred_type(const HIRType &type, bool floating)
{
    const Constraint constraint { UnaryTypeConstraint(floating ? UnaryTypeConstraint::Kind::Floating
                                                               : UnaryTypeConstraint::Kind::Numeric,
                                      type_table_.intern(type)),
        { } };
    if (const auto result = ConstraintEvaluator(type_table_).evaluate(constraint);
        !result.deferred())
        return result.satisfied();
    record_type_constraint(constraint, active_span_);
    return true;
}

[[nodiscard]] bool TypeChecker::integer_or_deferred_type(const HIRType &type)
{
    const Constraint constraint {
        UnaryTypeConstraint(UnaryTypeConstraint::Kind::Integer, type_table_.intern(type)), { }
    };
    if (const auto result = ConstraintEvaluator(type_table_).evaluate(constraint);
        !result.deferred())
        return result.satisfied();
    record_type_constraint(constraint, active_span_);
    return true;
}

[[nodiscard]] bool TypeChecker::boolean_or_deferred_type(const HIRType &type)
{
    if (is_scalar_value(type, bool_type_))
        return true;
    if (!is_current_type_parameter(type))
        return false;
    record_type_constraint(
        { BinaryTypeConstraint(BinaryTypeConstraint::Kind::Equal, type_table_.intern(type),
              type_table_.intern(builtin_type(bool_type_, bool_type_->name))),
            { } },
        active_span_);
    return true;
}

void TypeChecker::require_constant(Constraint constraint)
{
    const auto checkpoint = diagnostics_.checkpoint();
    type_table_.complete_instances();
    TypeSubstitution substitution(type_table_);
    constraint.transform([&](TypeId id) { return substitution.apply(id); },
        [&](const auto &value) { return substitution.constant(value); });
    if (diagnostics_.changed_since(checkpoint))
        return;
    if (const auto valid
        = ConstraintEvaluator(type_table_, &symbols_.instances).evaluate(constraint);
        !valid.deferred()) {
        if (valid.failure()) {
            const auto span = constraint.origins.front();
            const auto *binary = std::get_if<BinaryConstantConstraint>(&constraint.payload);
            report(span.file_index,
                binary && binary->kind == BinaryConstantConstraint::Kind::Equal
                    ? "constant arguments or array lengths do not match"
                    : binary ? "duplicate switch case value"
                    : std::holds_alternative<Representable>(constraint.payload)
                    ? "generic constant argument is out of range or has the wrong kind"
                    : "constant expression is invalid",
                span);
            diagnostics_.back().related_origins.assign(
                constraint.origins.begin() + 1, constraint.origins.end());
        }
        return;
    }
    if (current_function_)
        constraints_[current_function_].add(constraint.payload, constraint.origins, type_table_);
}

void TypeChecker::check_generic_arguments(const std::vector<SymbolId> &parameters,
    const std::vector<GenericArgument> &arguments, SourceSpan span)
{
    if (parameters.size() != arguments.size()) {
        report(current_file_, "wrong number of generic arguments", span);
        return;
    }
    TypeSubstitution substitution(type_table_, parameters, arguments);
    for (std::size_t index = 0; index < parameters.size(); ++index) {
        const auto &parameter = symbols_.generic_parameters.at(parameters[index]);
        if (parameter.variadic) {
            if (!arguments[index].is_pack()) {
                report(current_file_, "generic parameter pack requires an argument sequence", span);
                continue;
            }
            const auto &elements = arguments[index].pack();
            if (parameter.kind != GenericParameter::Kind::Type) {
                for (const auto &element : elements)
                    check_bound(element, parameter, substitution, span);
                continue;
            }
            if (std::ranges::any_of(
                    elements, [](const auto &element) { return !element.is_type(); })) {
                report(current_file_, "generic argument kind does not match its parameter", span);
                continue;
            }
            for (auto bound : bounds(parameter.symbol).interfaces())
                for (const auto &requirement : substitution.expand(bound))
                    check_generic_argument(GenericArgument(requirement.subject), parameter.kind,
                        type_table_.records[requirement.interface], span);
            continue;
        }
        check_bound(arguments[index], parameter, substitution, span);
    }
}

void TypeChecker::check_bound(const GenericArgument &argument, const GenericParameter &parameter,
    TypeSubstitution &substitution, SourceSpan span)
{
    if (parameter.constant_type)
        return check_generic_argument(argument, parameter.kind,
            type_table_.records[substitution.apply(*parameter.constant_type)], span);
    if (bounds(parameter.symbol).entries().empty())
        return check_generic_argument(argument, parameter.kind, std::nullopt, span);
    for (auto b : bounds(parameter.symbol).interfaces()) {
        const auto term = b.interface;
        auto checkpoint = diagnostics_.checkpoint();
        check_generic_argument(
            argument, parameter.kind, type_table_.records[substitution.apply(term)], span);
        if (diagnostics_.changed_since(checkpoint))
            break;
    }
}

void TypeChecker::check_generic_argument(const GenericArgument &argument,
    GenericParameter::Kind kind, const std::optional<HIRType> &bound, SourceSpan span)
{
    span.file_index = current_file_;
    if ((kind == GenericParameter::Kind::Type) != argument.is_type()) {
        report(current_file_, "generic argument kind does not match its parameter", span);
        return;
    }
    if (!bound)
        return;
    if (argument.is_type()) {
        if (!satisfies_interface_constraint(type_table_.records[argument.type_id()], *bound))
            report(current_file_,
                std::format("function type argument does not satisfy its interface constraint `{}`",
                    type_table_.display(type_table_.intern(*bound))),
                span);
    } else {
        const auto category = argument.constant().category();
        const auto resolved_bound = resolve_alias(*bound);
        if (kind == GenericParameter::Kind::String
            && (category == ConstantExpression::Category::String
                || category == ConstantExpression::Category::Aggregate)) {
            const auto &value = argument.constant();
            if (value.is_typed()) {
                if (!same_or_deferred_type(constant_type(value), resolved_bound))
                    report_type_mismatch(current_file_, "generic constant argument", resolved_bound,
                        constant_type(value), span);
            } else if (!value.dependent() && resolved_bound.array_length
                && !resolved_bound.array_length->dependent()) {
                if (!constant_matches_type(value, resolved_bound))
                    report_type_mismatch(current_file_, "generic constant argument", resolved_bound,
                        constant_type(value), span);
            } else {
                require_constant(
                    { Representable(value, type_table_.intern(resolved_bound)), { span } });
            }
            return;
        }
        const bool correct_kind = kind == GenericParameter::Kind::Boolean
            ? category == ConstantExpression::Category::Boolean
            : kind == GenericParameter::Kind::String
            ? category == ConstantExpression::Category::String
            : category == ConstantExpression::Category::Integer;
        if (!correct_kind) {
            const auto expected = kind == GenericParameter::Kind::Boolean ? "boolean"
                : kind == GenericParameter::Kind::String                  ? "string"
                                                                          : "integer";
            const auto actual = category == ConstantExpression::Category::Boolean ? "boolean"
                : category == ConstantExpression::Category::String                ? "string"
                : category == ConstantExpression::Category::Floating              ? "floating"
                : category == ConstantExpression::Category::Aggregate             ? "aggregate"
                                                                                  : "integer";
            report(current_file_,
                "generic constant argument type mismatch: expected " + std::string(expected)
                    + " value, got " + actual,
                span);
            return;
        }
        require_constant({ kind == GenericParameter::Kind::Boolean
                ? ConstraintPayload { UnaryConstantConstraint(
                      UnaryConstantConstraint::Kind::Boolean, argument.constant()) }
                : ConstraintPayload { Representable(
                      argument.constant(), resolved_type_id(*bound)) },
            { span } });
    }
}

void TypeChecker::record_type_constraint(const Constraint &predicate, SourceSpan span)
{
    if (!current_function_ || symbols_.parameters.at(current_function_).empty())
        return;
    if (!predicate.any_type_operand(
            [&](TypeId id) { return contains_current_type_parameter(type_table_.records[id]); }))
        return;
    if (span.end_offset == 0)
        span = active_span_;
    constraints_[current_function_].add(predicate.payload, { span }, type_table_);
}
} // namespace ryo::compiler
