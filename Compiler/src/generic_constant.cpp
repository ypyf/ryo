#include <ryo/compiler/type_checker.hpp>

#include <algorithm>
#include <format>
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
        arguments.emplace_back(argument.is_type()
                ? GenericArgument { TypeSubstitution(type_table_, effect_arguments_)
                          .apply(argument.type_id()) }
                : GenericArgument { TypeSubstitution(type_table_, effect_arguments_)
                          .constant(argument.constant()) });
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
                : GenericArgument { *application.elements[i] });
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
    const auto annotated = [&](const TypeExpr &syntax) -> std::optional<ConstantExpression> {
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
                if (parameter.kind != GenericParameter::Kind::Type && parameter.constraint)
                    return from_type(type_table_.records[*parameter.constraint]);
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
                    if (auto result = annotated(type))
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
                        if (local.kind == VarDecl::Kind::Var)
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
        if (argument.is_type()) {
            check_constant_type(type_table_.records[argument.type_id()], span.file_index);
            if (diagnostics_.size() != checkpoint)
                return std::nullopt;
        }
        if (parameter.constraint && !argument.is_type()) {
            const auto type = TypeSubstitution(type_table_, bindings).apply(*parameter.constraint);
            if (parameter.variadic
                && argument.constant().kind == ConstantExpression::Kind::Aggregate) {
                for (const auto &element : argument.constant().elements)
                    if (element)
                        check_generic_argument(GenericArgument { *element }, parameter.kind,
                            type_table_.records[type], span);
            } else
                check_generic_argument(argument, parameter.kind, type_table_.records[type], span);
            if (diagnostics_.size() != checkpoint)
                return std::nullopt;
            auto value = argument.constant();
            if (!parameter.variadic)
                value = contextualize_constant(std::move(value), type_table_.records[type]);
            if (!parameter.variadic && (constant_integer_type(type_table_.records[type]))) {
                const auto integer = constant_integer_type(type_table_.records[type]);
                value = ConstantExpression::unary(ScalarOperator::None, std::move(value));
                value.kind = ConstantExpression::Kind::Contextual;
                value.integer_type = integer;
            }
            argument = GenericArgument { TypeSubstitution(type_table_).constant(value) };
        }
        bindings.bind(ids[i], argument);
        if (argument.is_type()) {
            concrete &= !TypeAnalysis(type_table_).inspect(argument.type_id()).dependent;
            key += std::format(";t{}", argument.type_id());
        } else {
            concrete &= !argument.constant().dependent();
            key += ";v" + argument.constant().identity();
        }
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
                argument.is_type() ? ConstantExpression { } : argument.constant()));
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
    auto saved_facts = std::exchange(facts_, { });
    facts_.checked_type_expressions = saved_facts.checked_type_expressions;
    std::optional<HIRType> expected;
    if (declaration.declared_type) {
        expected = TypeSubstitution(type_table_, effect_arguments_)
                       .apply(resolve_type_syntax(
                           *declaration.declared_type, current_file_, current_parameters()));
        check_constant_type(*expected, current_file_);
    }
    auto execution = declaration.body ? execute_constant_block(*declaration.body)
                                      : ConstantBlockResult { ConstantBlockResult::Flow::Return,
                                            execute_constant_expression(*declaration.expression) };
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

std::optional<ConstantExpression> TypeChecker::execute_constant_expression(const Expr &expression)
{
    if (!charge_constant_work(1, expression.span))
        return std::nullopt;
    const auto checkpoint = diagnostics_.size();
    auto value = resolve_constant_syntax(expression, current_file_, current_parameters());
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
        switch (statement.kind) {
        case Stmt::Kind::Expression:
            execute_constant_expression(*statement.expression);
            break;
        case Stmt::Kind::Return:
            if (!statement.expression) {
                report(current_file_, "generic constant return requires a value", statement.span);
                return { };
            }
            return { ConstantBlockResult::Flow::Return,
                execute_constant_expression(*statement.expression) };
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
                if (local.declared_type->omitted_array_length) {
                    type.emplace();
                    type->kind = HIRType::Kind::Array;
                    type->span = local.declared_type->span;
                    type->arguments.emplace_back(type_table_.intern(resolve_type_syntax(
                        *local.declared_type->element, current_file_, current_parameters())));
                } else {
                    type = TypeSubstitution(type_table_, effect_arguments_)
                               .apply(resolve_type_syntax(
                                   *local.declared_type, current_file_, current_parameters()));
                    check_constant_type(*type, current_file_);
                }
            }
            std::optional<ConstantExpression> value;
            if (local.expression) {
                value = execute_constant_expression(*local.expression);
                if (!value)
                    break;
                if (!type)
                    type = constant_type(*value);
                if (local.declared_type && local.declared_type->omitted_array_length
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
            scopes_.back().emplace(local.name, LocalBinding { id, std::nullopt, false, nullptr });
            constant_frames_.back().emplace(
                local.name, ConstantFrameBinding { std::move(value), id });
            break;
        }
        case Stmt::Kind::Assignment: {
            const bool element_assignment = statement.expression->kind == Expr::Kind::Bracket
                && statement.expression->children.size() == 1
                && statement.expression->generic_arguments.size() == 1
                && statement.expression->generic_arguments.front().expression
                && statement.expression->children.front()->kind == Expr::Kind::Name;
            const auto &name = element_assignment ? statement.expression->children.front()->value
                                                  : statement.expression->value;
            if (!element_assignment && statement.expression->kind != Expr::Kind::Name) {
                report(current_file_, "compile-time assignment requires a local variable",
                    statement.span);
                break;
            }
            const auto *local = local_binding(name);
            if (!local || local->read_only) {
                report(current_file_, "compile-time assignment requires a mutable local variable",
                    statement.span);
                break;
            }
            auto value = execute_constant_expression(*statement.second_expression);
            if (!value)
                break;
            if (element_assignment) {
                auto index = execute_constant_expression(
                    *statement.expression->generic_arguments.front().expression);
                if (!index)
                    break;
                const auto offset = concrete_integer(*index);
                if (!offset || !offset->to_uint64()) {
                    report(current_file_, "array index must be a non-negative constant",
                        statement.span);
                    break;
                }
                for (auto frame = constant_frames_.rbegin(); frame != constant_frames_.rend();
                    ++frame) {
                    const auto found = frame->find(name);
                    if (found == frame->end())
                        continue;
                    if (!found->second.value
                        || found->second.value->kind != ConstantExpression::Kind::Aggregate) {
                        report(current_file_,
                            "compile-time array assignment requires an array local",
                            statement.span);
                        break;
                    }
                    auto &array = *found->second.value;
                    const auto position = offset->to_uint64();
                    if (!position || *position >= array.elements.size()) {
                        report(current_file_, "array index is out of bounds", statement.span);
                        break;
                    }
                    const auto type = type_table_.records[found->second.type];
                    const auto element_type = type_table_.records[type.arguments.front().type_id()];
                    value = convert_constant_value(std::move(*value), element_type, statement.span);
                    if (!value || !charge_constant_value(*value, statement.span))
                        break;
                    array.elements[static_cast<std::size_t>(*position)]
                        = std::make_shared<const ConstantExpression>(std::move(*value));
                    break;
                }
                break;
            }
            for (auto frame = constant_frames_.rbegin(); frame != constant_frames_.rend();
                ++frame) {
                const auto found = frame->find(name);
                if (found == frame->end())
                    continue;
                const auto type = type_table_.records[found->second.type];
                if (statement.assignment_operator != SyntaxOperator::Assign) {
                    if (!found->second.value) {
                        report(current_file_, "read of uninitialized compile-time variable",
                            statement.span);
                        break;
                    }
                    const auto operation = resolve_scalar_operator(statement.assignment_operator);
                    if (value->category() == ConstantExpression::Category::String
                        || value->category() == ConstantExpression::Category::Aggregate) {
                        report(current_file_,
                            "invalid compound assignment in compile-time evaluation",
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
                bool condition = false;
                if (value) {
                    const auto scalar = evaluate(*value);
                    if (!scalar || !std::holds_alternative<bool>(*scalar)) {
                        report(current_file_, "if condition must have type bool",
                            statement.expression->span);
                    } else {
                        condition = std::get<bool>(*scalar);
                        collect_type_captures_ = false;
                        if (condition) {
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
            const auto &expression = *statement.expression;
            const auto type_operand = resolve_type_operand(expression);
            const bool type_iteration = type_operand.has_value();
            std::optional<ConstantExpression> iterable;
            HIRType tuple;
            if (type_iteration) {
                tuple = resolve_alias(*type_operand);
                if (tuple.kind != HIRType::Kind::Tuple) {
                    report(current_file_, "compile-time expansion requires a tuple type",
                        expression.span);
                    break;
                }
            } else {
                iterable = execute_constant_expression(expression);
                if (!iterable)
                    break;
                tuple = resolve_alias(constant_type(*iterable));
                if (tuple.kind != HIRType::Kind::Tuple
                    || iterable->kind != ConstantExpression::Kind::Aggregate
                    || iterable->elements.size() != tuple.arguments.size()) {
                    report(current_file_, "compile-time expansion requires a constant tuple value",
                        expression.span);
                    break;
                }
            }
            for (std::size_t index = 0; index < tuple.arguments.size(); ++index) {
                if (!charge_constant_work(1, statement.span))
                    break;
                scopes_.emplace_back();
                constant_frames_.emplace_back();
                type_capture_scopes_.emplace_back();
                const auto bind = [&](const std::string &name, TypeId type,
                                      std::optional<ConstantExpression> value) {
                    if (name == "_")
                        return;
                    if (!scopes_.back()
                            .emplace(name, LocalBinding { type, std::nullopt, false, nullptr })
                            .second)
                        report(current_file_, "duplicate local binding", statement.span);
                    else
                        constant_frames_.back().emplace(
                            name, ConstantFrameBinding { std::move(value), type });
                };
                if (type_iteration) {
                    if (statement.expansion_item != "_")
                        type_capture_scopes_.back().emplace(statement.expansion_item,
                            type_table_.records[tuple.arguments[index].type_id()]);
                } else {
                    bind(statement.expansion_item, tuple.arguments[index].type_id(),
                        *iterable->elements[index]);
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
            report(current_file_, "statement is not permitted in compile-time evaluation",
                statement.span);
            break;
        }
        if (diagnostics_.size() != checkpoint)
            return { };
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
        const auto value = evaluate(*condition);
        if (!value || !std::holds_alternative<bool>(*value)) {
            report(
                current_file_, "while condition must have type bool", statement.expression->span);
            return { };
        }
        if (!std::get<bool>(*value))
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

TypeChecker::ConstantBlockResult TypeChecker::execute_constant_switch(const Stmt &statement)
{
    const auto checkpoint = diagnostics_.size();

    const auto value = execute_constant_expression(*statement.expression);
    if (!value)
        return { };
    const auto inspected = constant_type(*value);
    const auto *enum_type = find_enum(inspected);
    if (enum_type == nullptr || value->kind != ConstantExpression::Kind::Aggregate) {
        const auto resolved = resolve_alias(inspected);
        const bool scalar = constant_integer_type(resolved).has_value()
            || constant_primitive(resolved) == bool_type_;
        if (!scalar) {
            report(current_file_, "value switch requires an integer or bool value",
                statement.expression->span);
            return { };
        }
        std::unordered_set<std::string> seen;
        const std::vector<StmtPtr> *selected = nullptr;
        const std::vector<StmtPtr> *fallback = nullptr;
        for (std::size_t index = 0; index < statement.cases.size(); ++index) {
            const auto &clause = statement.cases[index];
            if (clause.wildcard) {
                if (fallback)
                    report(current_file_, "duplicate switch default case", statement.span);
                fallback = &clause.body;
                continue;
            }
            if (!clause.value) {
                report(current_file_, "value switch case must be a constant expression",
                    clause.pattern ? clause.pattern->span : statement.span);
                continue;
            }
            auto case_value = execute_constant_expression(*clause.value);
            if (!case_value)
                continue;
            case_value
                = convert_constant_value(std::move(*case_value), inspected, clause.value->span);
            if (!case_value)
                continue;
            if (!seen.insert(case_value->identity()).second) {
                report(current_file_, "duplicate switch case value", clause.value->span);
                continue;
            }
            if (!selected && case_value->identity() == value->identity())
                selected = &clause.body;
        }
        if (!selected)
            selected = fallback;
        if (diagnostics_.size() != checkpoint)
            return { };
        if (selected) {
            auto result = execute_constant_block(*selected);
            if (result.flow != ConstantBlockResult::Flow::Next)
                return result;
        }
        return { };
    }
    if (value->kind != ConstantExpression::Kind::Aggregate) {
        report(current_file_, "pattern requires an enum value", statement.span);
        return { };
    }
    const auto pattern_info = [&](const EnumPattern &pattern) {
        if (pattern.enum_type) {
            const auto type = TypeSubstitution(type_table_, effect_arguments_)
                                  .apply(resolve_type_syntax(
                                      *pattern.enum_type, current_file_, current_parameters()));
            facts_.checked_type_expressions[&*pattern.enum_type] = type_table_.intern(type);
        }
        return check_enum_pattern(pattern, inspected, *enum_type, "compile-time pattern");
    };
    const std::vector<StmtPtr> *selected = nullptr;
    const std::vector<StmtPtr> *fallback = nullptr;
    std::optional<EnumPatternInfo> selected_pattern;
    if (statement.pattern) {
        const auto info = pattern_info(*statement.pattern);
        if (info) {
            if (info->variant->name == value->variant_name) {
                selected = &statement.body;
                selected_pattern = info;
            } else
                selected = &statement.else_body;
        }
    } else {
        std::unordered_set<std::string> seen;
        for (std::size_t index = 0; index < statement.cases.size(); ++index) {
            const auto &arm = statement.cases[index];
            if (arm.wildcard) {
                if (fallback)
                    report(current_file_, "duplicate switch default case", statement.span);
                fallback = &arm.body;
                continue;
            }
            if (!arm.pattern) {
                report(current_file_, "enum switch case must be an enum pattern",
                    arm.value ? arm.value->span : statement.span);
                continue;
            }
            const auto info = pattern_info(*arm.pattern);
            if (!info)
                continue;
            if (!seen.insert(info->variant->name).second)
                report(current_file_, "duplicate switch case", arm.pattern->span);
            if (info->variant->name == value->variant_name) {
                selected = &arm.body;
                selected_pattern = info;
            }
        }
        if (!fallback && seen.size() != enum_type->variants.size())
            report(
                current_file_, "switch must cover every enum variant exactly once", statement.span);
        if (!selected)
            selected = fallback;
    }
    if (diagnostics_.size() != checkpoint || !selected)
        return { };
    scopes_.emplace_back();
    constant_frames_.emplace_back();
    type_capture_scopes_.emplace_back();
    if (selected_pattern && selected_pattern->binding && !value->elements.empty()) {
        const auto id = type_table_.intern(*selected_pattern->payload_type);
        const auto &name = *selected_pattern->binding;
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
