#include <ranges>
#include <ryo/compiler/core.hpp>

#include <algorithm>
#include <ryo/compiler/type_checker.hpp>

namespace ryo::compiler {

namespace {

bool complete_constant(const ConstantExpression &value, bool aggregate_component = false)
{
    if (value.kind == ConstantExpression::Kind::Invalid)
        return aggregate_component;
    if (value.kind == ConstantExpression::Kind::Aggregate)
        return std::all_of(value.elements.begin(), value.elements.end(),
            [](const auto &element) { return element && complete_constant(*element, true); });
    return value.dependent() || evaluate(value).has_value();
}

} // namespace

const std::unordered_map<std::string, SymbolId> &TypeChecker::current_parameters() const
{
    static const std::unordered_map<std::string, SymbolId> empty;
    return current_function_   ? symbols_.scopes.at(current_function_)
        : constant_parameters_ ? *constant_parameters_
                               : empty;
}

const std::vector<std::string> &TypeChecker::current_parameter_names() const
{
    static const std::vector<std::string> empty;
    return current_function_ ? current_function_->generic_parameters : empty;
}

void TypeChecker::check_constant_type(const HIRType &type, std::size_t file)
{
    if (binding_syntax_) {
        pending_constant_types_.emplace_back(type, file);
        return;
    }
    validate_type(type, file, current_parameter_names());
}

void TypeChecker::resolve_constant_queries(const ConstantExpression &expression)
{
    if (expression.kind == ConstantExpression::Kind::Deferred) {
        auto &query = constant_queries_.at(expression.parameter);
        if (query.state == ConstantQuery::State::Complete)
            return;
        if (query.state == ConstantQuery::State::Active) {
            report(query.file, "cyclic constant query dependency", query.expression->span);
            return;
        }
        query.state = ConstantQuery::State::Active;
        const auto saved_file = std::exchange(current_file_, query.file);
        const auto *saved_parameters = std::exchange(constant_parameters_, &query.parameters);
        auto value = resolve_constant_syntax(*query.expression, query.file, query.parameters);
        if (value) {
            resolve_constant_queries(*value);
            if (diagnostics_.empty())
                *query.value = std::move(*value);
        } else {
            report(query.file, "array length query requires a fixed-size array",
                query.expression->span);
        }
        constant_parameters_ = saved_parameters;
        current_file_ = saved_file;
        query.state = ConstantQuery::State::Complete;
        return;
    }
    if (expression.left)
        resolve_constant_queries(*expression.left);
    if (expression.right)
        resolve_constant_queries(*expression.right);
    for (const auto &element : expression.elements)
        if (element)
            resolve_constant_queries(*element);
}

const TypeChecker::LocalBinding *TypeChecker::local_binding(std::string_view name) const
{
    for (const auto &scope : std::views::reverse(scopes_))
        if (const auto found = scope.find(std::string(name)); found != scope.end())
            return &found->second;
    return nullptr;
}

const VarDecl *TypeChecker::lookup_constant_binding(const Expr &expression) const
{
    const auto *variable = lookup_variable(expression, current_file_);
    return variable && variable->declaration->kind == VarDecl::Kind::Const ? variable->declaration
                                                                           : nullptr;
}

const VarDecl *TypeChecker::constant_location_root(const Expr &expression) const
{
    if (expression.kind == Expr::Kind::Name && is_local_name(expression.value)) {
        const auto *binding = local_binding(expression.value);
        return binding && binding->read_only && binding->type && binding->constant_declaration
                && binding->constant && binding->constant->is_typed()
            ? binding->constant_declaration
            : nullptr;
    }
    if (const auto *variable = lookup_variable(expression, current_file_); variable
        && variable->declaration->kind == VarDecl::Kind::Const
        && !files_[variable->file_index].is_virtual) {
        const auto *binding = variable->declaration;
        const auto value = constant_values_.find(binding);
        if (value != constant_values_.end() && value->second && value->second->is_typed())
            return binding;
    }
    if ((expression.kind == Expr::Kind::Selector || expression.kind == Expr::Kind::Bracket)
        && !expression.children.empty())
        return constant_location_root(*expression.children.front());
    return nullptr;
}

const TypeDecl *TypeChecker::constant_primitive(HIRType type)
{
    std::unordered_set<SymbolId> seen;
    for (;;) {
        const auto *declaration = declaration_for(type);
        if (!declaration || !seen.insert(symbols_.id(declaration)).second)
            return nullptr;
        if (core_primitive(*declaration))
            return declaration;
        if (declaration->kind != TypeDecl::Kind::Alias || !declaration->underlying
            || declaration->underlying->terms.size() != 1)
            return nullptr;
        auto target = resolve_type_syntax(*declaration->underlying, type_decl_file(*declaration),
            symbols_.scopes.at(declaration));
        type = TypeSubstitution(type_table_, symbols_.parameters.at(declaration), type.arguments)
                   .apply(target);
    }
}

std::optional<ConstantIntegerType> TypeChecker::constant_integer_type(HIRType type)
{
    const auto *declaration = constant_primitive(std::move(type));
    const auto *primitive = declaration ? core_primitive(*declaration) : nullptr;
    if (!primitive || !primitive->layout.scalar_signed || primitive->boolean)
        return std::nullopt;
    return type_table_.integer_type(
        type_table_.intern(builtin_type(declaration, declaration->name)));
}

HIRType TypeChecker::constant_type(const ConstantExpression &constant)
{
    if (constant.result_type)
        return type_table_.records[*constant.result_type];
    if (constant.kind == ConstantExpression::Kind::Aggregate
        && constant.aggregate_type < type_table_.records.size())
        return type_table_.records[constant.aggregate_type];
    if (constant.category() == ConstantExpression::Category::Floating) {
        const auto name = "f" + std::to_string(constant.float_type.value_or(64));
        for (const auto *declaration : scalar_types_)
            if (declaration->name == name)
                return builtin_type(declaration, name);
    }
    if (constant.category() == ConstantExpression::Category::Boolean)
        return builtin_type(bool_type_, bool_type_->name);
    if (constant.category() == ConstantExpression::Category::String && constant.is_typed())
        return type_table_.records[byte_slice_type_];
    if (constant.category() == ConstantExpression::Category::String) {
        HIRType type;
        type.kind = HIRType::Kind::Array;
        type.arguments.emplace_back(type_table_.intern(
            builtin_type(types_.at(SymbolKey { core_module, "u8" }).declaration, "u8")));
        type.array_length = ConstantExpression::integer_value(
            BigInt(static_cast<std::int64_t>(constant.bytes.size())));
        return type_table_.records[type_table_.intern(type)];
    }
    if (constant.category() == ConstantExpression::Category::Floating) {
        const auto name = "f" + std::to_string(constant.float_type.value_or(64));
        for (const auto *declaration : scalar_types_)
            if (declaration->name == name)
                return builtin_type(declaration, name);
    }
    if (constant.integer_type) {
        const auto &type = *constant.integer_type;
        const auto name = type.pointer_sized
            ? (type.is_signed ? "isize" : "usize")
            : (type.is_signed ? "i" : "u") + std::to_string(type.bits);
        for (const auto *declaration : scalar_types_)
            if (declaration->name == name)
                return builtin_type(declaration, name);
    }
    return builtin_type(default_integer_type_, default_integer_type_->name);
}

bool TypeChecker::constant_matches_type(const ConstantExpression &value, const HIRType &target)
{
    if (value.category() == ConstantExpression::Category::Aggregate)
        return type_table_.equivalent(
            value.result_type.value_or(value.aggregate_type), type_table_.intern(target));
    const auto category = value.category();
    const auto resolved_target = resolve_alias(target);
    if (category == ConstantExpression::Category::String
        && type_table_.is_byte_array(type_table_.intern(resolved_target))) {
        if (value.is_typed())
            return type_table_.equivalent(
                type_table_.intern(constant_type(value)), type_table_.intern(target));
        const auto length = concrete_integer(*resolved_target.array_length);
        return length && length->to_uint64() == value.bytes.size();
    }
    return (category == ConstantExpression::Category::Integer
               && (constant_integer_type(target)
                   || (!value.is_typed() && type_table_.float_type(type_table_.intern(target)))))
        || (category == ConstantExpression::Category::Floating
            && type_table_.float_type(type_table_.intern(target)))
        || (category == ConstantExpression::Category::Boolean
            && constant_primitive(target) == bool_type_)
        || (category == ConstantExpression::Category::String
            && type_table_.is_byte_slice(type_table_.intern(target))
            && (!value.is_typed()
                || type_table_.is_byte_slice(type_table_.intern(constant_type(value)))));
}

ConstantExpression TypeChecker::contextualize_constant(
    ConstantExpression value, const HIRType &target)
{
    const auto tuple = resolve_alias(target);
    if (value.category() == ConstantExpression::Category::String
        && (tuple.kind == HIRType::Kind::Array || tuple.kind == HIRType::Kind::Slice)) {
        value.result_type = type_table_.intern(target);
        value.typed = true;
        return value;
    }
    if (tuple.kind == HIRType::Kind::Tuple && value.kind == ConstantExpression::Kind::Aggregate
        && tuple.arguments.size() == value.elements.size()) {
        std::vector<ConstantExpression> components;
        components.reserve(value.elements.size());
        for (std::size_t i = 0; i < value.elements.size(); ++i)
            components.push_back(contextualize_constant(
                *value.elements[i], type_table_.records[tuple.arguments[i].type_id()]));
        return ConstantExpression::aggregate_value(
            type_table_.intern(tuple), std::move(components));
    }
    const auto integer = constant_integer_type(target);
    if (integer && value.category() == ConstantExpression::Category::Integer && !value.is_typed()) {
        auto result = ConstantExpression::unary(ScalarOperator::None, std::move(value));
        result.kind = ConstantExpression::Kind::Contextual;
        result.integer_type = integer;
        result.typed = true;
        return result;
    }
    if (const auto bits = type_table_.float_type(type_table_.intern(target)); bits
        && (value.category() == ConstantExpression::Category::Floating
            || (value.category() == ConstantExpression::Category::Integer && !value.is_typed()))) {
        auto result = ConstantExpression::unary(ScalarOperator::None, std::move(value));
        result.kind = ConstantExpression::Kind::Contextual;
        result.float_type = bits;
        result.typed = true;
        return result;
    }
    return value;
}

std::optional<ConstantExpression> TypeChecker::check_const_binding(const Expr &initializer,
    const std::optional<ConstraintExpr> &annotation, std::size_t file,
    const std::unordered_map<std::string, SymbolId> &parameters)
{
    const auto saved_execution = std::exchange(executing_constant_, false);
    struct RestoreExecution {
        bool &flag;
        bool saved;
        ~RestoreExecution() { flag = saved; }
    } restore_execution { executing_constant_, saved_execution };
    if (depends_on_error(initializer)) {
        check_error_dependencies(initializer);
        return std::nullopt;
    }
    const auto previous_diagnostics = diagnostics_.size();
    std::optional<HIRType> annotation_type;
    if (annotation) {
        annotation_type = resolve_type_syntax(*annotation, file, parameters);
        check_constant_type(*annotation_type, file);
        if (diagnostics_.size() != previous_diagnostics)
            return std::nullopt;
    }
    auto value = resolve_constant_syntax(initializer, file, parameters, ConstantContext::Required,
        annotation_type ? &*annotation_type : nullptr);
    if (!value) {
        if (diagnostics_.size() == previous_diagnostics)
            report(file, "const initializer must be a constant expression", initializer.span);
        return std::nullopt;
    }
    if (annotation_type) {
        const auto &type = *annotation_type;
        if (initializer.kind == Expr::Kind::TupleLiteral
            && resolve_alias(type).kind == HIRType::Kind::Tuple) {
            const auto validate = [&](const Expr &syntax, const ConstantExpression &constant,
                                      const HIRType &expected, const auto &self) -> bool {
                const auto tuple = resolve_alias(expected);
                if (syntax.kind != Expr::Kind::TupleLiteral || tuple.kind != HIRType::Kind::Tuple)
                    return constant_matches_type(constant, expected);
                if (tuple.arguments.size() != syntax.children.size()
                    || constant.elements.size() != tuple.arguments.size())
                    return false;
                for (std::size_t i = 0; i < tuple.arguments.size(); ++i)
                    if (!self(*syntax.children[i], *constant.elements[i],
                            type_table_.records[tuple.arguments[i].type_id()], self))
                        return false;
                return true;
            };
            if (!validate(initializer, *value, type, validate)) {
                report_type_mismatch(
                    file, "const initializer", type, constant_type(*value), initializer.span);
                return std::nullopt;
            }
            value = contextualize_constant(std::move(*value), type);
        }
        if (const auto integer = constant_integer_type(type);
            integer && value->category() == ConstantExpression::Category::Integer) {
            if (value->integer_type && !value->integer_type->converts_to(*integer)) {
                report_type_mismatch(
                    file, "const initializer", type, constant_type(*value), initializer.span);
                return std::nullopt;
            }
            value = contextualize_constant(std::move(*value), type);
        } else if (const auto bits = type_table_.float_type(type_table_.intern(type)); bits
            && (value->category() == ConstantExpression::Category::Floating
                || (value->category() == ConstantExpression::Category::Integer
                    && !value->is_typed()))) {
            if (value->float_type && *value->float_type > *bits) {
                report_type_mismatch(
                    file, "const initializer", type, constant_type(*value), initializer.span);
                return std::nullopt;
            }
            value = contextualize_constant(std::move(*value), type);
        } else if ((value->category() == ConstantExpression::Category::Aggregate
                       && constant_matches_type(*value, type))
            || (value->category() == ConstantExpression::Category::Boolean
                && constant_primitive(type) == bool_type_)
            || (value->category() == ConstantExpression::Category::String
                && constant_matches_type(*value, type))) {
            value = contextualize_constant(std::move(*value), type);
            value->typed = true;
        } else {
            report_type_mismatch(
                file, "const initializer", type, constant_type(*value), initializer.span);
            return std::nullopt;
        }
    }
    *value = TypeSubstitution(type_table_, effect_arguments_).constant(*value);
    if (!value->dependent() && !complete_constant(*value)) {
        report(file, "invalid constant expression in const initializer", initializer.span);
        return std::nullopt;
    }
    if (value->dependent() && current_function_) {
        auto span = initializer.span;
        span.file_index = file;
        require_constant(
            { UnaryConstantConstraint(UnaryConstantConstraint::Kind::Defined, *value), { span } });
    }
    return value;
}

std::optional<ConstantExpression> TypeChecker::resolve_const_binding(const VarRef &binding)
{
    if (const auto found = constant_values_.find(binding.declaration);
        found != constant_values_.end())
        return found->second;
    if (!active_constants_.insert(binding.declaration).second) {
        report(binding.file_index,
            "cyclic const dependency involving `" + binding.declaration->name + "`",
            binding.declaration->span);
        return std::nullopt;
    }
    const auto saved_file = std::exchange(current_file_, binding.file_index);
    const auto saved_execution = std::exchange(executing_constant_, false);
    const auto *saved_function = std::exchange(current_function_, nullptr);
    auto saved_arguments = std::exchange(effect_arguments_, { });
    const auto *saved_parameters = std::exchange(constant_parameters_, nullptr);
    auto saved_scopes = std::move(scopes_);
    scopes_.clear();
    const auto checkpoint = diagnostics_.checkpoint();
    auto value = check_const_binding(*binding.declaration->expression,
        binding.declaration->declared_type, binding.file_index, { });
    scopes_ = std::move(saved_scopes);
    effect_arguments_ = std::move(saved_arguments);
    constant_parameters_ = saved_parameters;
    current_function_ = saved_function;
    current_file_ = saved_file;
    executing_constant_ = saved_execution;
    active_constants_.erase(binding.declaration);
    if (condition_bindings_ && diagnostics_.changed_since(checkpoint))
        return std::nullopt;
    constant_values_.emplace(binding.declaration, value);
    return value;
}

std::optional<ConstantExpression> TypeChecker::expression_constant(const Expr &expression)
{
    if (const auto found = facts_.constant_expressions.find(&expression);
        found != facts_.constant_expressions.end())
        return found->second;
    auto value = resolve_constant_syntax(
        expression, current_file_, current_parameters(), ConstantContext::Ordinary);
    if (value)
        value = TypeSubstitution(type_table_, effect_arguments_).constant(*value);
    facts_.constant_expressions.emplace(&expression, value);
    return value;
}

std::optional<CompileTimeValue> TypeChecker::constant_value(const Expr &expression)
{
    const auto constant = expression_constant(expression);
    return constant ? evaluate(*constant) : std::nullopt;
}

std::optional<ConstantExpression> TypeChecker::untyped_numeric(const Expr &expression)
{
    const auto constant = expression_constant(expression);
    return constant
            && (constant->category() == ConstantExpression::Category::Integer
                || constant->category() == ConstantExpression::Category::Floating)
            && !constant->is_typed()
        ? constant
        : std::nullopt;
}

} // namespace ryo::compiler
