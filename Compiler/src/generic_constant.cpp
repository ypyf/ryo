#include <ranges>
#include <ryo/compiler/type_checker.hpp>

#include <algorithm>
#include <format>
#include <functional>
#include <limits>
#include <utility>

namespace ryo::compiler {

bool TypeChecker::charge_constant_work(std::size_t amount, SourceSpan span)
{
    if (amount > constant_limits_.work - std::min(constant_work_, constant_limits_.work)) {
        report(current_file_, "generic constant computation budget exceeded", span);
        return false;
    }
    constant_work_ += amount;
    return true;
}

bool TypeChecker::charge_constant_value(const ConstantExpression &value, SourceSpan span)
{
    std::size_t bytes = sizeof(ConstantExpression) + value.bytes.size();
    if (value.kind == ConstantExpression::Kind::Integer)
        bytes += (value.integer.bit_width() + 7) / 8;
    if (bytes > constant_limits_.memory - std::min(constant_memory_, constant_limits_.memory)) {
        report(current_file_, "generic constant memory budget exceeded", span);
        return false;
    }
    constant_memory_ += bytes;
    if (!charge_constant_work(1 + bytes / 64, span))
        return false;
    for (const auto &element : value.elements)
        if (!charge_constant_value(*element, span))
            return false;
    return true;
}

bool TypeChecker::charge_constant_operation(ScalarOperator operation,
    const ConstantExpression &left, const ConstantExpression &right, SourceSpan span)
{
    if (!constant_depth_)
        return true;
    const auto a = evaluate(left);
    const auto b = evaluate(right);
    std::size_t bytes = sizeof(ConstantExpression);
    std::size_t work = 1;
    if (a && b) {
        if (const auto *x = std::get_if<BigInt>(&*a)) {
            if (const auto *y = std::get_if<BigInt>(&*b)) {
                auto bits = std::max(x->bit_width(), y->bit_width()) + 1;
                if (operation == ScalarOperator::Multiply) {
                    bits = x->bit_width() + y->bit_width();
                    const auto limbs = (x->bit_width() + 63) / 64;
                    const auto other = (y->bit_width() + 63) / 64;
                    if (other > constant_limits_.work / limbs)
                        return charge_constant_work(constant_limits_.work, span)
                            && charge_constant_work(1, span);
                    work += limbs * other;
                } else if (operation == ScalarOperator::ShiftLeft) {
                    const auto count = y->to_unsigned_bounded(1000000);
                    if (count)
                        bits = x->bit_width() + *count;
                }
                bytes += (bits + 7) / 8;
            }
        } else if (const auto *x = std::get_if<std::string>(&*a))
            if (const auto *y = std::get_if<std::string>(&*b))
                bytes += x->size() + y->size();
    }
    if (bytes > constant_limits_.memory - std::min(constant_memory_, constant_limits_.memory)) {
        report(current_file_, "generic constant memory budget exceeded", span);
        return false;
    }
    constant_memory_ += bytes;
    return charge_constant_work(work + bytes / 64, span);
}

std::optional<ConstantExpression> TypeChecker::convert_constant_value(
    ConstantExpression value, const HIRType &target, SourceSpan span)
{
    const auto resolved = resolve_alias(target);
    if (resolved.kind == HIRType::Kind::Tuple && value.kind == ConstantExpression::Kind::Aggregate
        && value.elements.size() == resolved.arguments.size()
        && resolve_alias(constant_type(value)).kind == HIRType::Kind::Tuple) {
        std::vector<ConstantExpression> elements;
        for (std::size_t i = 0; i < value.elements.size(); ++i) {
            auto element = convert_constant_value(
                *value.elements[i], type_table_.records[resolved.arguments[i].type_id()], span);
            if (!element)
                return std::nullopt;
            elements.emplace_back(std::move(*element));
        }
        return ConstantExpression::aggregate_value(type_table_.intern(target), std::move(elements));
    }
    bool compatible = constant_matches_type(value, target);
    const auto id = type_table_.intern(target);
    if (value.integer_type) {
        const auto integer = constant_integer_type(target);
        compatible &= integer && value.integer_type->converts_to(*integer);
    }
    if (value.float_type) {
        const auto bits = type_table_.float_type(id);
        compatible &= bits && *value.float_type <= *bits;
    }
    if (!compatible) {
        report_type_mismatch(
            current_file_, "compile-time value", target, constant_type(value), span);
        return std::nullopt;
    }
    value = contextualize_constant(std::move(value), target);
    if (const auto integer = constant_integer_type(target);
        integer && value.integer_type != integer) {
        value = ConstantExpression::unary(ScalarOperator::None, std::move(value));
        value.kind = ConstantExpression::Kind::Contextual;
        value.integer_type = integer;
    }
    if (const auto bits = type_table_.float_type(id); bits && value.float_type != bits) {
        value = ConstantExpression::unary(ScalarOperator::None, std::move(value));
        value.kind = ConstantExpression::Kind::Contextual;
        value.float_type = bits;
    }
    value = TypeSubstitution(type_table_, effect_arguments_).constant(value);
    const auto complete = [&](const ConstantExpression &component, const auto &self) -> bool {
        if (component.kind == ConstantExpression::Kind::Invalid)
            return true;
        if (component.kind != ConstantExpression::Kind::Aggregate)
            return evaluate(component).has_value();
        return std::ranges::all_of(component.elements,
            [&](const auto &element) { return element && self(*element, self); });
    };
    if (!complete(value, complete)) {
        report(current_file_, "constant value is not representable in its type", span);
        return std::nullopt;
    }
    value.typed = true;
    return value;
}

std::optional<ConstantExpression> TypeChecker::apply_generic_constant(const VarRef &binding,
    const Expr &application, std::size_t file,
    const std::unordered_map<std::string, SymbolId> &parameters)
{
    const auto &declaration = *binding.declaration;
    if (declaration.is_private && module_key(file) != module_key(binding.file_index)) {
        report(file, "private const binding cannot be referenced from another module",
            application.span);
        return std::nullopt;
    }
    if (condition_bindings_)
        bind_condition_parameters(
            &declaration, binding.file_index, declaration.parameter_constraints);
    auto supplied
        = normalize_generic_constant_arguments(declaration, application, file, parameters);
    if (!supplied)
        return std::nullopt;
    std::vector<GenericArgument> arguments;
    arguments.reserve(supplied->size());
    const auto checkpoint = diagnostics_.size();
    const auto &ids = symbols_.parameters.at(&declaration);
    for (std::size_t index = 0; index < supplied->size(); ++index) {
        const auto syntax_span = index < application.generic_arguments.size()
            ? application.generic_arguments[index].span
            : application.span;
        const auto &parameter = symbols_.generic_parameters.at(ids[index]);
        auto argument = (*supplied)[index];
        if (parameter.kind != GenericParameter::Kind::Type && argument.is_type()) {
            report(file, "generic value argument must be a constant expression", syntax_span);
            return std::nullopt;
        }
        arguments.emplace_back(TypeSubstitution(type_table_, effect_arguments_).argument(argument));
    }
    if (diagnostics_.size() != checkpoint)
        return std::nullopt;
    auto span = application.span;
    span.file_index = file;
    return evaluate_generic_constant(binding, std::move(arguments), span);
}

ConstantExpression TypeChecker::specialize_constant_application(
    const ConstantExpression &application)
{
    std::vector<GenericArgument> arguments;
    arguments.reserve(application.argument_types.size());
    for (std::size_t i = 0; i < application.argument_types.size(); ++i)
        arguments.emplace_back(application.argument_types[i]
                ? GenericArgument { *application.argument_types[i] }
                : GenericArgument::decode(*application.elements[i]));
    auto result
        = evaluate_generic_constant(generic_constant_declarations_.at(application.parameter),
            std::move(arguments), application.application_span);
    if (result)
        return *result;
    ConstantExpression invalid;
    invalid.kind = ConstantExpression::Kind::Invalid;
    return invalid;
}

std::optional<ConstantExpression> TypeChecker::generic_constant_contract(const VarRef &binding)
{
    const auto &declaration = *binding.declaration;
    if (condition_bindings_)
        bind_condition_parameters(
            &declaration, binding.file_index, declaration.parameter_constraints);
    if (const auto found = constant_contracts_.find(&declaration);
        found != constant_contracts_.end())
        return found->second;
    if (!active_constant_contracts_.insert(&declaration).second)
        return std::nullopt;
    const auto from_type = [&](const HIRType &type) {
        ConstantExpression result;
        if (const auto integer = constant_integer_type(type))
            result.integer_type = integer;
        else if (constant_primitive(type) == bool_type_)
            result = ConstantExpression::boolean_value(false);
        else if (type_table_.is_byte_slice(type_table_.intern(type)))
            result = ConstantExpression::string_value({ });
        else if (const auto bits = type_table_.float_type(type_table_.intern(type))) {
            result = ConstantExpression::float_value(BigFloat { });
            result.float_type = bits;
        } else
            result = ConstantExpression::aggregate_value(type_table_.intern(type), { });
        result.typed = true;
        return result;
    };
    const auto &scope = symbols_.scopes.at(&declaration);
    const auto annotated
        = [&](const ConstraintExpr &constraint) -> std::optional<ConstantExpression> {
        if (constraint.terms.size() != 1)
            return std::nullopt;
        const auto &syntax = constraint.terms.front();
        if (syntax.kind != TypeExpr::Kind::Named || !syntax.generic_arguments.empty())
            return std::nullopt;
        if (!syntax.qualifier && scope.contains(syntax.name))
            return std::nullopt;
        const auto *reference = lookup_type(syntax, binding.file_index);
        if (!reference || !reference->declaration->parameters.empty())
            return std::nullopt;
        return from_type(builtin_type(reference->declaration, reference->declaration->name));
    };
    std::unordered_map<std::string, ConstantExpression> locals;
    // A signature anchor uses only syntax and declared parameters. It must not
    // resolve names or operations inside a branch that has not been selected.
    const auto anchor
        = [&](const Expr &expression, const auto &self) -> std::optional<ConstantExpression> {
        switch (expression.kind) {
        case Expr::Kind::Integer:
            return ConstantExpression::integer_value(BigInt { });
        case Expr::Kind::Floating:
            return ConstantExpression::float_value(BigFloat { });
        case Expr::Kind::Boolean:
            return ConstantExpression::boolean_value(false);
        case Expr::Kind::String:
            return ConstantExpression::string_value({ });
        case Expr::Kind::Name:
            if (const auto found = locals.find(expression.value); found != locals.end())
                return found->second;
            if (const auto found = scope.find(expression.value); found != scope.end()) {
                const auto &parameter = symbols_.generic_parameters.at(found->second);
                if (parameter.kind != GenericParameter::Kind::Type && parameter.constant_type)
                    return from_type(type_table_.records[*parameter.constant_type]);
            }
            break;
        case Expr::Kind::Unary:
            if (expression.syntax_operator == SyntaxOperator::LogicalNot) {
                auto operand = self(*expression.children.front(), self);
                if (!operand)
                    return std::nullopt;
                auto result = ConstantExpression::boolean_value(false);
                result.typed = operand->is_typed();
                return result;
            }
            return self(*expression.children.front(), self);
        case Expr::Kind::Binary: {
            const auto operation
                = scalar_operator_kind(resolve_scalar_operator(expression.syntax_operator));
            auto left = self(*expression.children.front(), self);
            auto right = self(*expression.children.back(), self);
            if (operation == ScalarOperatorKind::Equality
                || operation == ScalarOperatorKind::Ordering
                || operation == ScalarOperatorKind::Logical) {
                if (!left || !right)
                    return std::nullopt;
                auto result = ConstantExpression::boolean_value(false);
                result.typed = left->is_typed() || right->is_typed();
                return result;
            }
            if (left && right && left->category() == right->category()) {
                if (left->integer_type && right->integer_type) {
                    const auto common
                        = ConstantIntegerType::common(*left->integer_type, *right->integer_type);
                    if (!common)
                        return std::nullopt;
                    left->integer_type = common;
                } else if (right->is_typed())
                    left = right;
                return left;
            }
            break;
        }
        case Expr::Kind::TypePredicate:
            return ConstantExpression::boolean_value(false);
        case Expr::Kind::Call:
            if (!expression.children.empty()) {
                const auto &callee = *expression.children.front();
                if (callee.kind == Expr::Kind::Name
                    && (callee.value == "sizeof" || callee.value == "alignof")) {
                    ConstantExpression size;
                    size.integer_type = ConstantIntegerType { 64, false, true };
                    return size;
                }
                if (callee.kind == Expr::Kind::Name) {
                    TypeExpr type;
                    type.kind = TypeExpr::Kind::Named;
                    type.name = callee.value;
                    if (auto result = annotated(ConstraintExpr { { type }, type.span }))
                        return result;
                }
                if (!(callee.kind == Expr::Kind::Name && locals.contains(callee.value)))
                    if (const auto *target = lookup_variable(callee, binding.file_index);
                        target && !target->declaration->generic_parameters.empty()) {
                        auto contract = generic_constant_contract(*target);
                        if (contract
                            && !TypeAnalysis(type_table_)
                                .inspect(type_table_.intern(constant_type(*contract)))
                                .dependent)
                            return contract;
                    }
            }
            break;
        default:
            break;
        }
        return std::nullopt;
    };
    std::optional<ConstantExpression> result;
    if (declaration.declared_type)
        result
            = from_type(resolve_type_syntax(*declaration.declared_type, binding.file_index, scope));
    else if (declaration.expression)
        result = anchor(*declaration.expression, anchor);
    else if (declaration.body) {
        const auto returns = [&](const auto &body, const auto &self) -> void {
            auto outer_locals = locals;
            for (const auto &statement : body) {
                if (statement->kind == Stmt::Kind::Declaration) {
                    const auto &local = *statement->declaration;
                    auto contract = local.declared_type ? annotated(*local.declared_type)
                        : local.expression              ? anchor(*local.expression, anchor)
                                                        : std::nullopt;
                    if (contract) {
                        if (local.kind != VarDecl::Kind::Const)
                            contract = from_type(constant_type(*contract));
                        locals.insert_or_assign(local.name, *contract);
                    }
                }
                if (statement->kind == Stmt::Kind::Return && statement->expression && !result)
                    result = anchor(*statement->expression, anchor);
                self(statement->body, self);
                self(statement->else_body, self);
                for (const auto &arm : statement->cases)
                    self(arm.body, self);
            }
            locals = std::move(outer_locals);
        };
        returns(*declaration.body, returns);
    }
    active_constant_contracts_.erase(&declaration);
    constant_contracts_.emplace(&declaration, result);
    return result;
}

std::optional<ConstantExpression> TypeChecker::evaluate_generic_constant(
    const VarRef &binding, std::vector<GenericArgument> arguments, SourceSpan span)
{
    const auto &declaration = *binding.declaration;
    const auto &ids = symbols_.parameters.at(&declaration);
    const auto checkpoint = diagnostics_.size();
    GenericBindings bindings;
    bool concrete = true;
    std::string key = std::format("{}:{}", binding.file_index, declaration.name);
    for (std::size_t i = 0; i < ids.size(); ++i) {
        auto &argument = arguments[i];
        const auto &parameter = symbols_.generic_parameters.at(ids[i]);
        const auto prepare = [&](GenericArgument &element, const auto &self) -> void {
            if (element.is_pack()) {
                auto elements = element.pack();
                key.push_back('[');
                for (auto &entry : elements)
                    self(entry, self);
                key.push_back(']');
                element = GenericArgument { std::move(elements) };
                return;
            }
            if (element.is_type()) {
                check_constant_type(type_table_.records[element.type_id()], span.file_index);
                concrete &= !TypeAnalysis(type_table_).inspect(element.type_id()).dependent;
                key += std::format(";t{}", element.type_id());
                return;
            }
            if (parameter.constant_type) {
                const auto type
                    = TypeSubstitution(type_table_, bindings).apply(*parameter.constant_type);
                check_generic_argument(element, parameter.kind, type_table_.records[type], span);
                auto value = contextualize_constant(element.constant(), type_table_.records[type]);
                if (const auto integer = constant_integer_type(type_table_.records[type])) {
                    value = ConstantExpression::unary(ScalarOperator::None, std::move(value));
                    value.kind = ConstantExpression::Kind::Contextual;
                    value.integer_type = integer;
                }
                element = GenericArgument { TypeSubstitution(type_table_).constant(value) };
            }
            concrete &= !element.constant().dependent();
            key += ";v" + element.constant().identity();
        };
        prepare(argument, prepare);
        if (diagnostics_.size() != checkpoint)
            return std::nullopt;
        bindings.bind(ids[i], argument);
    }
    check_generic_arguments(ids, arguments, span);
    if (diagnostics_.size() != checkpoint)
        return std::nullopt;
    if (!concrete || defer_constant_applications_) {
        ConstantExpression application;
        application.kind = ConstantExpression::Kind::Application;
        application.application_span = span;
        auto found = std::ranges::find_if(generic_constant_declarations_,
            [&](const auto &entry) { return entry.declaration == &declaration; });
        if (found == generic_constant_declarations_.end()) {
            application.parameter
                = static_cast<std::uint32_t>(generic_constant_declarations_.size());
            generic_constant_declarations_.emplace_back(binding);
        } else
            application.parameter
                = static_cast<std::uint32_t>(found - generic_constant_declarations_.begin());
        for (const auto &argument : arguments) {
            application.argument_types.emplace_back(argument.is_type()
                    ? std::optional<std::uint32_t> { argument.type_id() }
                    : std::nullopt);
            application.elements.emplace_back(std::make_shared<const ConstantExpression>(
                argument.is_type() ? ConstantExpression { } : argument.encode()));
        }
        auto contract = generic_constant_contract(binding);
        if (!contract) {
            report(span.file_index, "generic constant requires a result annotation", span);
            return std::nullopt;
        }
        *contract = TypeSubstitution(type_table_, bindings).constant(*contract);
        application.result_type = type_table_.intern(declaration.declared_type
                ? TypeSubstitution(type_table_, bindings)
                      .apply(resolve_type_syntax(*declaration.declared_type, binding.file_index,
                          symbols_.scopes.at(&declaration)))
                : constant_type(*contract));
        application.integer_type = contract->integer_type;
        application.float_type = contract->float_type;
        application.typed = contract->is_typed();
        application.left = std::make_shared<const ConstantExpression>(std::move(*contract));
        return application;
    }
    if (const auto found = constant_instances_.find(key); found != constant_instances_.end())
        return found->second;
    if (active_constant_instances_.contains(key)) {
        report(span.file_index, std::format("cyclic generic constant evaluation: {}", key), span);
        return std::nullopt;
    }
    if (constant_depth_ >= constant_limits_.depth
        || constant_instances_.size() + active_constant_instances_.size()
            >= constant_limits_.instances) {
        report(span.file_index, "generic constant evaluation resource limit exceeded", span);
        return std::nullopt;
    }
    if (constant_depth_ == 0)
        constant_work_ = 0;
    ++constant_depth_;
    active_constant_instances_.insert(key);
    constant_trace_.emplace_back(declaration.name, span);
    const auto saved_file = std::exchange(current_file_, binding.file_index);
    const auto saved_function = std::exchange(current_function_, nullptr);
    const auto saved_parameters
        = std::exchange(constant_parameters_, &symbols_.scopes.at(&declaration));
    const auto saved_execution = std::exchange(executing_constant_, true);
    auto saved_arguments = std::exchange(effect_arguments_, std::move(bindings));
    auto saved_scopes = std::exchange(scopes_, { });
    auto saved_frames = std::exchange(constant_frames_, { });
    auto saved_type_captures = std::exchange(type_capture_scopes_, { });
    auto saved_pending_captures = std::exchange(pending_type_captures_, { });
    const auto saved_capture_mode = std::exchange(collect_type_captures_, false);
    CheckedExpressions saved_facts;
    std::swap(facts_, saved_facts);
    facts_.checked_type_expressions = saved_facts.checked_type_expressions;
    std::optional<HIRType> expected;
    if (declaration.declared_type) {
        expected = TypeSubstitution(type_table_, effect_arguments_)
                       .apply(resolve_type_syntax(
                           *declaration.declared_type, current_file_, current_parameters()));
        check_constant_type(*expected, current_file_);
    }
    const auto saved_return = std::exchange(constant_return_type_, expected ? &*expected : nullptr);
    auto execution = declaration.body
        ? execute_constant_block(*declaration.body)
        : ConstantBlockResult { ConstantBlockResult::Flow::Return,
              execute_constant_expression(*declaration.expression, constant_return_type_) };
    constant_return_type_ = saved_return;
    if (execution.flow == ConstantBlockResult::Flow::Break
        || execution.flow == ConstantBlockResult::Flow::Continue)
        report(current_file_, "loop control statement is outside a loop", span);
    auto value = std::move(execution.value);
    if (execution.flow != ConstantBlockResult::Flow::Return)
        value.reset();
    if (!value && diagnostics_.size() == checkpoint)
        report(current_file_, "generic constant body must return a value", declaration.span);
    if (value && expected)
        value = convert_constant_value(std::move(*value), *expected, declaration.span);
    if (value && !expected) {
        const auto contract = generic_constant_contract(binding);
        if (!contract)
            report(
                current_file_, "generic constant requires a result annotation", declaration.span);
        else if (value->category() != contract->category()
            || value->is_typed() != contract->is_typed()
            || value->integer_type != contract->integer_type
            || value->float_type != contract->float_type)
            report(current_file_, "generic constant result does not match its inferred contract",
                declaration.span);
    }
    if (value && !charge_constant_value(*value, declaration.span))
        value.reset();
    if (diagnostics_.size() != checkpoint) {
        value.reset();
        if (constant_trace_.size() <= 8) {
            DiagnosticRecord note(span.file_index, span,
                "while evaluating generic constant " + constant_trace_.back().first);
            note.severity = DiagnosticSeverity::Note;
            diagnostics_.push_back(std::move(note));
        }
    }
    facts_ = std::move(saved_facts);
    constant_frames_ = std::move(saved_frames);
    type_capture_scopes_ = std::move(saved_type_captures);
    pending_type_captures_ = std::move(saved_pending_captures);
    collect_type_captures_ = saved_capture_mode;
    scopes_ = std::move(saved_scopes);
    effect_arguments_ = std::move(saved_arguments);
    executing_constant_ = saved_execution;
    constant_parameters_ = saved_parameters;
    current_function_ = saved_function;
    current_file_ = saved_file;
    active_constant_instances_.erase(key);
    --constant_depth_;
    constant_trace_.pop_back();
    if (value)
        constant_instances_.emplace(key, value);
    return value;
}

void TypeChecker::execute_compile_error(const Expr &expression, std::size_t file,
    const std::unordered_map<std::string, SymbolId> &parameters)
{
    if (expression.children.size() != 2
        || !expression.children.front()->generic_arguments.empty()) {
        report(file, "compile_error requires exactly one message and no generic arguments",
            expression.span);
        return;
    }
    const auto checkpoint = diagnostics_.size();
    auto message = resolve_constant_syntax(*expression.children[1], file, parameters);
    if (message)
        message = TypeSubstitution(type_table_, effect_arguments_).constant(*message);
    if (diagnostics_.size() != checkpoint)
        return;
    std::optional<std::string> text;
    if (message && !message->dependent()) {
        if (const auto value = evaluate(*message)) {
            if (const auto *bytes = std::get_if<std::string>(&*value))
                text = *bytes;
        } else if (message->kind == ConstantExpression::Kind::Aggregate) {
            const auto type = resolve_alias(constant_type(*message));
            if (type.kind == HIRType::Kind::Array && !type.arguments.empty()
                && type_table_.equivalent(type.arguments[0].type_id(),
                    type_table_.intern(builtin_type(
                        types_.at(SymbolKey { core_module, "u8" }).declaration, "u8")))) {
                text.emplace();
                for (const auto &element : message->elements) {
                    const auto byte = element ? concrete_integer(*element) : std::nullopt;
                    const auto integer = byte ? byte->to_unsigned_bounded(255) : std::nullopt;
                    if (!integer) {
                        text.reset();
                        break;
                    }
                    text->push_back(static_cast<char>(*integer));
                }
            }
        }
    }
    if (!text) {
        report(file, "compile_error message must be a compile-time string",
            expression.children[1]->span);
        return;
    }
    report(file, *text, expression.span);
}

std::optional<ConstantExpression> TypeChecker::execute_constant_expression(
    const Expr &expression, const HIRType *expected)
{
    if (!charge_constant_work(1, expression.span))
        return std::nullopt;
    const auto checkpoint = diagnostics_.size();
    auto value = resolve_constant_syntax(
        expression, current_file_, current_parameters(), ConstantContext::Required, expected);
    if (value)
        value = TypeSubstitution(type_table_, effect_arguments_).constant(*value);
    const auto complete = [&](const ConstantExpression &component, const auto &self) -> bool {
        if (component.kind == ConstantExpression::Kind::Invalid)
            return true;
        if (component.kind != ConstantExpression::Kind::Aggregate)
            return evaluate(component).has_value();
        return std::ranges::all_of(component.elements,
            [&](const auto &element) { return element && self(*element, self); });
    };
    if (!value || value->kind == ConstantExpression::Kind::Invalid || value->dependent()
        || !complete(*value, complete)) {
        if (diagnostics_.size() == checkpoint)
            report(current_file_, "invalid operation in compile-time evaluation", expression.span);
        return std::nullopt;
    }
    return value;
}

TypeChecker::ConstantBlockResult TypeChecker::execute_constant_block(
    const std::vector<StmtPtr> &body)
{
    scopes_.emplace_back();
    constant_frames_.emplace_back();
    type_capture_scopes_.emplace_back();
    struct PopScope {
        TypeChecker &checker;
        ~PopScope()
        {
            checker.scopes_.pop_back();
            checker.constant_frames_.pop_back();
            checker.type_capture_scopes_.pop_back();
        }
    } pop { *this };
    for (const auto &node : body) {
        const auto &statement = *node;
        const auto checkpoint = diagnostics_.size();
        if (!charge_constant_work(1, statement.span))
            return { };
        if (statement.kind == Stmt::Kind::Return) {
            if (!statement.expression) {
                report(current_file_, "generic constant return requires a value", statement.span);
                return { };
            }
            return { ConstantBlockResult::Flow::Return,
                execute_constant_expression(*statement.expression, constant_return_type_) };
        }
        auto result = execute_constant_statement(statement);
        if (result.flow != ConstantBlockResult::Flow::Next)
            return result;
        if (diagnostics_.size() != checkpoint)
            return { };
    }
    return { };
}

TypeChecker::ConstantBlockResult TypeChecker::execute_constant_statement(const Stmt &statement)
{
    switch (statement.kind) {
    case Stmt::Kind::Expression:
        execute_constant_expression(*statement.expression);
        break;
    case Stmt::Kind::Declaration: {
        const auto &local = *statement.declaration;
        if (scopes_.back().contains(local.name)) {
            report(current_file_, "duplicate local binding", local.span);
            break;
        }
        if (local.kind == VarDecl::Kind::Const) {
            auto value = check_const_binding(
                *local.expression, local.declared_type, current_file_, current_parameters());
            if (value) {
                const auto type = type_table_.intern(constant_type(*value));
                scopes_.back().emplace(local.name, LocalBinding { type, value, true, &local });
            }
            break;
        }
        std::optional<HIRType> type;
        if (local.declared_type) {
            if (local.declared_type->inferred_length()) {
                type.emplace();
                type->kind = HIRType::Kind::Array;
                type->span = local.declared_type->span;
                type->arguments.emplace_back(type_table_.intern(
                    resolve_type_syntax(*local.declared_type->terms.front().element, current_file_,
                        current_parameters())));
            } else {
                type = TypeSubstitution(type_table_, effect_arguments_)
                           .apply(resolve_type_syntax(
                               *local.declared_type, current_file_, current_parameters()));
                check_constant_type(*type, current_file_);
            }
        }
        std::optional<ConstantExpression> value;
        if (local.expression) {
            value = execute_constant_expression(*local.expression, type ? &*type : nullptr);
            if (!value)
                break;
            if (!type)
                type = constant_type(*value);
            if (local.declared_type && local.declared_type->inferred_length()
                && value->kind == ConstantExpression::Kind::Aggregate) {
                type->array_length = ConstantExpression::integer_value(
                    BigInt(static_cast<std::int64_t>(value->elements.size())));
                check_constant_type(*type, current_file_);
            }
            value = convert_constant_value(std::move(*value), *type, local.span);
            if (!value || !charge_constant_value(*value, local.span))
                break;
        }
        if (!type)
            break;
        const auto id = type_table_.intern(*type);
        if (!value && type->kind == HIRType::Kind::Array && type->array_length) {
            if (const auto length = concrete_integer(*type->array_length)) {
                const auto count = length->to_uint64();
                if (!count)
                    break;
                std::vector<ConstantExpression> elements;
                ConstantExpression uninitialized;
                uninitialized.kind = ConstantExpression::Kind::Invalid;
                elements.resize(static_cast<std::size_t>(*count), uninitialized);
                value = ConstantExpression::aggregate_value(id, std::move(elements));
            }
        }
        scopes_.back().emplace(local.name,
            LocalBinding { id, std::nullopt, local.kind == VarDecl::Kind::Let, nullptr });
        constant_frames_.back().emplace(local.name, ConstantFrameBinding { std::move(value), id });
        break;
    }
    case Stmt::Kind::Assignment: {
        struct Component {
            bool is_index = false;
            std::string field;
            std::size_t index = 0;
        };
        std::vector<Component> components;
        const Expr *root = statement.expression.get();
        std::function<bool(const Expr &)> collect_components = [&](const Expr &target) {
            if (target.kind == Expr::Kind::Name) {
                root = &target;
                return true;
            }
            if (target.kind == Expr::Kind::Selector && target.children.size() == 1) {
                if (!collect_components(*target.children.front()))
                    return false;
                components.push_back(Component { false, target.value, 0 });
                return true;
            }
            if (target.kind == Expr::Kind::Bracket && target.children.size() == 1
                && target.generic_arguments.size() == 1
                && target.generic_arguments.front().expression) {
                if (!collect_components(*target.children.front()))
                    return false;
                auto index
                    = execute_constant_expression(*target.generic_arguments.front().expression);
                const auto integer = index ? concrete_integer(*index) : std::nullopt;
                const auto offset = integer ? integer->to_uint64() : std::nullopt;
                if (!offset || *offset > std::numeric_limits<std::size_t>::max()) {
                    report(current_file_, "aggregate index must be a non-negative constant",
                        target.span);
                    return false;
                }
                components.push_back(Component { true, { }, static_cast<std::size_t>(*offset) });
                return true;
            }
            return false;
        };
        if (!collect_components(*statement.expression) || root->kind != Expr::Kind::Name) {
            report(
                current_file_, "compile-time assignment requires a local variable", statement.span);
            break;
        }
        const auto &name = root->value;
        const auto *local = local_binding(name);
        if (!local || local->read_only) {
            report(current_file_, "compile-time assignment requires a mutable local variable",
                statement.span);
            break;
        }
        if (!components.empty()) {
            for (auto &constant_frame : std::views::reverse(constant_frames_)) {
                const auto found = constant_frame.find(name);
                if (found == constant_frame.end())
                    continue;
                if (!found->second.value
                    || found->second.value->kind != ConstantExpression::Kind::Aggregate) {
                    report(current_file_, "compile-time assignment requires an aggregate local",
                        statement.span);
                    break;
                }
                std::vector<std::size_t> positions;
                positions.reserve(components.size());
                auto type_id = found->second.type;
                bool valid_path = true;
                bool access_error = false;
                for (const auto &component : components) {
                    const auto &type = type_table_.records[type_table_.resolve_alias(type_id)];
                    if (component.is_index) {
                        if (type.kind != HIRType::Kind::Array
                            && type.kind != HIRType::Kind::Tuple) {
                            valid_path = false;
                            break;
                        }
                        const auto position = component.index;
                        if (position >= type.arguments.size()
                            && type.kind == HIRType::Kind::Tuple) {
                            valid_path = false;
                            break;
                        }
                        if (type.kind == HIRType::Kind::Array && type.array_length) {
                            const auto length = concrete_integer(*type.array_length);
                            const auto count = length ? length->to_uint64() : std::nullopt;
                            if (!count || *count > std::numeric_limits<std::size_t>::max()
                                || position >= static_cast<std::size_t>(*count)) {
                                valid_path = false;
                                break;
                            }
                        }
                        positions.push_back(position);
                        type_id = type.kind == HIRType::Kind::Array
                            ? type.arguments.front().type_id()
                            : type.arguments[position].type_id();
                    } else {
                        if (type.kind != HIRType::Kind::Named) {
                            valid_path = false;
                            break;
                        }
                        const auto field = std::find_if(
                            type.fields.begin(), type.fields.end(), [&](const auto &candidate) {
                                return candidate.name == component.field;
                            });
                        if (field == type.fields.end()) {
                            valid_path = false;
                            break;
                        }
                        if (field->is_private) {
                            const auto *structure = find_structure(type);
                            if (structure
                                && module_key(type_decl_file(*structure))
                                    != module_key(current_file_)) {
                                report(current_file_,
                                    "private field cannot be accessed from another module",
                                    statement.span);
                                access_error = true;
                                valid_path = false;
                                break;
                            }
                        }
                        const auto field_index
                            = static_cast<std::size_t>(field - type.fields.begin());
                        positions.push_back(field_index);
                        type_id = field->type;
                    }
                }
                if (!valid_path) {
                    if (!access_error)
                        report(current_file_, "invalid compile-time aggregate assignment path",
                            statement.span);
                    break;
                }
                auto value = execute_constant_expression(
                    *statement.second_expression, &type_table_.records[type_id]);
                if (!value)
                    break;
                value = convert_constant_value(
                    std::move(*value), type_table_.records[type_id], statement.span);
                if (!value || !charge_constant_value(*value, statement.span))
                    break;
                const auto compound = statement.assignment_operator != SyntaxOperator::Assign
                    ? std::optional { resolve_scalar_operator(statement.assignment_operator) }
                    : std::nullopt;
                bool assignment_error = false;
                std::function<bool(ConstantExpression &, std::size_t)> assign_component =
                    [&](ConstantExpression &aggregate, std::size_t depth) {
                        const auto position = positions[depth];
                        if (position >= aggregate.elements.size())
                            return false;
                        if (depth + 1 == positions.size()) {
                            auto replacement = std::move(*value);
                            if (compound) {
                                if (!aggregate.elements[position]
                                    || aggregate.elements[position]->kind
                                        == ConstantExpression::Kind::Invalid) {
                                    report(current_file_,
                                        "read of uninitialized compile-time variable",
                                        statement.span);
                                    assignment_error = true;
                                    return false;
                                }
                                if (aggregate.elements[position]->category()
                                        == ConstantExpression::Category::String
                                    || aggregate.elements[position]->kind
                                        == ConstantExpression::Kind::Aggregate) {
                                    report(current_file_,
                                        "invalid compound assignment in compile-time evaluation",
                                        statement.span);
                                    assignment_error = true;
                                    return false;
                                }
                                if (!charge_constant_operation(*compound,
                                        *aggregate.elements[position], replacement, statement.span))
                                    return false;
                                replacement = ConstantExpression::binary(
                                    *compound, *aggregate.elements[position], replacement);
                                replacement.integer_type
                                    = aggregate.elements[position]->integer_type;
                                replacement.float_type = aggregate.elements[position]->float_type;
                            }
                            aggregate.elements[position]
                                = std::make_shared<const ConstantExpression>(
                                    std::move(replacement));
                            return true;
                        }
                        if (!aggregate.elements[position]
                            || aggregate.elements[position]->kind
                                != ConstantExpression::Kind::Aggregate)
                            return false;
                        auto child = *aggregate.elements[position];
                        if (!assign_component(child, depth + 1))
                            return false;
                        aggregate.elements[position]
                            = std::make_shared<const ConstantExpression>(std::move(child));
                        return true;
                    };
                if (!assign_component(*found->second.value, 0)) {
                    if (!assignment_error)
                        report(current_file_, "invalid compile-time aggregate assignment path",
                            statement.span);
                    break;
                }
                break;
            }
            break;
        }
        for (auto &constant_frame : std::views::reverse(constant_frames_)) {
            const auto found = constant_frame.find(name);
            if (found == constant_frame.end())
                continue;
            const auto type = type_table_.records[found->second.type];
            auto value = execute_constant_expression(*statement.second_expression, &type);
            if (!value)
                break;
            if (statement.assignment_operator != SyntaxOperator::Assign) {
                if (!found->second.value) {
                    report(current_file_, "read of uninitialized compile-time variable",
                        statement.span);
                    break;
                }
                const auto operation = resolve_scalar_operator(statement.assignment_operator);
                if (value->category() == ConstantExpression::Category::String
                    || value->category() == ConstantExpression::Category::Aggregate) {
                    report(current_file_, "invalid compound assignment in compile-time evaluation",
                        statement.span);
                    break;
                }
                if (scalar_operator_kind(operation) != ScalarOperatorKind::Shift) {
                    value = convert_constant_value(std::move(*value), type, statement.span);
                    if (!value)
                        break;
                }
                if (!charge_constant_operation(
                        operation, *found->second.value, *value, statement.span))
                    break;
                *value = ConstantExpression::binary(operation, *found->second.value, *value);
                value->integer_type = found->second.value->integer_type;
                value->float_type = found->second.value->float_type;
            }
            value = convert_constant_value(std::move(*value), type, statement.span);
            if (!value || !charge_constant_value(*value, statement.span))
                break;
            found->second.value = std::move(*value);
            break;
        }
        break;
    }
    case Stmt::Kind::Block: {
        auto result = execute_constant_block(statement.body);
        if (result.flow != ConstantBlockResult::Flow::Next)
            return result;
        break;
    }
    case Stmt::Kind::If: {
        if (!statement.pattern) {
            auto saved_pending = std::exchange(pending_type_captures_, { });
            const auto saved_mode = std::exchange(collect_type_captures_, true);
            scopes_.emplace_back();
            constant_frames_.emplace_back();
            type_capture_scopes_.emplace_back();
            auto value = execute_constant_expression(*statement.expression);
            ConstantBlockResult result;
            if (value) {
                if (const auto selected
                    = evaluate_condition(*value, statement.expression->span, "if")) {
                    collect_type_captures_ = false;
                    if (*selected) {
                        for (const auto &[name, capture] : pending_type_captures_) {
                            if (capture.is_type()) {
                                type_capture_scopes_.back().emplace(
                                    name, type_table_.records[capture.type_id()]);
                            } else {
                                auto captured = capture.constant();
                                const auto type = type_table_.intern(constant_type(captured));
                                scopes_.back().emplace(
                                    name, LocalBinding { type, captured, true, nullptr });
                            }
                        }
                        result = execute_constant_block(statement.body);
                    } else {
                        pending_type_captures_.clear();
                        result = execute_constant_block(statement.else_body);
                    }
                }
            }
            type_capture_scopes_.pop_back();
            constant_frames_.pop_back();
            scopes_.pop_back();
            pending_type_captures_ = std::move(saved_pending);
            collect_type_captures_ = saved_mode;
            if (result.flow != ConstantBlockResult::Flow::Next)
                return result;
            break;
        }
        [[fallthrough]];
    }
    case Stmt::Kind::Switch: {
        auto result = execute_constant_switch(statement);
        if (result.flow != ConstantBlockResult::Flow::Next)
            return result;
        break;
    }
    case Stmt::Kind::CompileTimeExpansion: {
        if (!valid_expansion_bindings(statement))
            break;
        const auto &expression = *statement.expression;
        GenericArgumentSyntax syntax;
        syntax.expression = statement.expression;
        auto elements = generic_pack(syntax, current_parameters());
        if (!elements) {
            auto iterable = execute_constant_expression(expression);
            if (!iterable)
                break;
            const auto tuple = resolve_alias(constant_type(*iterable));
            if (tuple.kind != HIRType::Kind::Tuple
                || iterable->kind != ConstantExpression::Kind::Aggregate
                || iterable->elements.size() != tuple.arguments.size()) {
                report(current_file_, "compile-time expansion requires a constant tuple value",
                    expression.span);
                break;
            }
            elements.emplace();
            for (const auto &element : iterable->elements)
                elements->emplace_back(*element);
        }
        std::size_t index = 0;
        for (const auto &element : *elements) {
            if (!charge_constant_work(1, statement.span))
                break;
            scopes_.emplace_back();
            constant_frames_.emplace_back();
            type_capture_scopes_.emplace_back();
            bind_expansion_index(statement, index++);
            const auto &name = statement.expansion_item;
            if (name != "_") {
                if (element.is_type())
                    type_capture_scopes_.back().emplace(
                        name, type_table_.records[element.type_id()]);
                else {
                    const auto type = type_table_.intern(constant_type(element.constant()));
                    scopes_.back().emplace(
                        name, LocalBinding { type, std::nullopt, false, nullptr });
                    constant_frames_.back().emplace(
                        name, ConstantFrameBinding { element.constant(), type });
                }
            }
            auto result = execute_constant_block(statement.body);
            type_capture_scopes_.pop_back();
            constant_frames_.pop_back();
            scopes_.pop_back();
            if (result.flow == ConstantBlockResult::Flow::Return)
                return result;
            if (result.flow == ConstantBlockResult::Flow::Break)
                break;
        }
        break;
    }
    case Stmt::Kind::Break:
        return { ConstantBlockResult::Flow::Break, std::nullopt };
    case Stmt::Kind::Continue:
        return { ConstantBlockResult::Flow::Continue, std::nullopt };
    case Stmt::Kind::While: {
        auto result = execute_constant_while(statement);
        if (result.flow != ConstantBlockResult::Flow::Next)
            return result;
        break;
    }
    default:
        report(
            current_file_, "statement is not permitted in compile-time evaluation", statement.span);
        break;
    }
    return { };
}

TypeChecker::ConstantBlockResult TypeChecker::execute_constant_while(const Stmt &statement)
{
    const auto checkpoint = diagnostics_.size();
    for (;;) {
        // Expression evaluation charges the shared budget even for empty bodies.
        const auto condition = execute_constant_expression(*statement.expression);
        if (!condition)
            return { };
        const auto value = evaluate_condition(*condition, statement.expression->span, "while");
        if (!value || !*value)
            return { };
        auto result = execute_constant_block(statement.body);
        if (diagnostics_.size() != checkpoint)
            return { };
        if (result.flow == ConstantBlockResult::Flow::Return)
            return result;
        if (result.flow == ConstantBlockResult::Flow::Break)
            return { };
    }
}

const SwitchCase *TypeChecker::select_constant_case(
    const Stmt &statement, const ConstantExpression &value)
{
    const auto inspected = resolve_alias(constant_type(value));
    const auto *enum_type = find_enum(inspected);
    if (!enum_type) {
        if (!constant_integer_type(inspected) && constant_primitive(inspected) != bool_type_) {
            report(current_file_, "value switch requires an integer or bool value",
                statement.expression->span);
            return nullptr;
        }
        if (!convert_constant_value(value, inspected, statement.expression->span))
            return nullptr;
    }
    const SwitchCase *fallback = nullptr;
    for (const auto &clause : statement.cases) {
        if (clause.wildcard) {
            if (fallback)
                report(current_file_, "duplicate switch default case", statement.span);
            fallback = &clause;
            continue;
        }
        if (enum_type) {
            if (!clause.pattern) {
                report(current_file_, "enum switch case must be an enum pattern",
                    clause.value ? clause.value->span : statement.span);
                return nullptr;
            }
            const auto &pattern = *clause.pattern;
            if (pattern.variant != value.variant_name)
                continue;
            if (pattern.enum_type)
                refresh_type_syntax(*pattern.enum_type);
            if (check_enum_pattern(pattern, inspected, *enum_type, "switch case"))
                return &clause;
            return nullptr;
        }
        if (!clause.value) {
            report(current_file_, "value switch case must be a constant expression",
                clause.pattern ? clause.pattern->span : statement.span);
            return nullptr;
        }
        auto candidate = executing_constant_ ? execute_constant_expression(*clause.value)
                                             : check_switch_case_value(*clause.value, inspected);
        if (candidate && executing_constant_)
            candidate
                = convert_constant_value(std::move(*candidate), inspected, clause.value->span);
        if (!candidate)
            return nullptr;
        if (candidate->dependent()) {
            defer_current_function();
            return nullptr;
        }
        if (*candidate == value)
            return &clause;
    }
    if (enum_type && !fallback)
        report(current_file_, "switch must cover the selected enum variant", statement.span);
    return fallback;
}

TypeChecker::ConstantBlockResult TypeChecker::execute_constant_switch(const Stmt &statement)
{
    const auto checkpoint = diagnostics_.size();
    const auto value = execute_constant_expression(*statement.expression);
    if (!value)
        return { };
    const std::vector<StmtPtr> *selected = nullptr;
    const EnumPattern *binding = nullptr;
    if (statement.pattern) {
        const auto inspected = constant_type(*value);
        const auto *enum_type = find_enum(inspected);
        if (!enum_type || value->kind != ConstantExpression::Kind::Aggregate) {
            report(current_file_, "pattern requires an enum value", statement.span);
            return { };
        }
        const auto &pattern = *statement.pattern;
        if (pattern.enum_type)
            refresh_type_syntax(*pattern.enum_type);
        if (!check_enum_pattern(pattern, inspected, *enum_type, "compile-time pattern"))
            return { };
        if (pattern.variant == value->variant_name) {
            selected = &statement.body;
            binding = &pattern;
        } else
            selected = &statement.else_body;
    } else if (const auto *clause = select_constant_case(statement, *value)) {
        selected = &clause->body;
        if (clause->pattern && find_enum(constant_type(*value)))
            binding = &*clause->pattern;
    }
    if (diagnostics_.size() != checkpoint || !selected)
        return { };
    scopes_.emplace_back();
    constant_frames_.emplace_back();
    type_capture_scopes_.emplace_back();
    if (binding && binding->binding) {
        const auto id = facts_.resolved_pattern_payloads.at(binding);
        const auto &name = *binding->binding;
        scopes_.back().emplace(name, LocalBinding { id, std::nullopt, false, nullptr });
        constant_frames_.back().emplace(
            name, ConstantFrameBinding { *value->elements.front(), id });
    }
    auto result = execute_constant_block(*selected);
    scopes_.pop_back();
    constant_frames_.pop_back();
    type_capture_scopes_.pop_back();
    if (result.flow != ConstantBlockResult::Flow::Next)
        return result;
    return { };
}

} // namespace ryo::compiler
