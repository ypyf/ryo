#include <ryo/compiler/interface_instances.hpp>
#include <ryo/compiler/type_solver.hpp>

#include <algorithm>
#include <set>

namespace ryo::compiler {

TypeId TypeSolution::resolve(TypeId id) const
{
    if (const auto found = resolved_.find(id); found != resolved_.end())
        return found->second;
    TypeId result;
    if (const auto found = bindings_.find(id); found != bindings_.end()) {
        result = resolve(found->second);
    } else {
        auto type = types_->records[types_->resolve_alias(id)];
        if (type.kind == HIRType::Kind::Inference)
            return id;
        for (auto &argument : type.arguments)
            argument = argument.is_type() ? GenericArgument { resolve(argument.type_id()) }
                                          : GenericArgument { resolve(argument.constant()) };
        if (type.array_length)
            type.array_length = resolve(*type.array_length);
        result = types_->intern(std::move(type));
    }
    resolved_.emplace(id, result);
    return result;
}

ConstantExpression TypeSolution::resolve(const ConstantExpression &expression) const
{
    // Constant bindings can themselves contain sizeof/alignof over inferred types.
    const auto resolve_types
        = [&](ConstantExpression value, const auto &self) -> ConstantExpression {
        if (value.type_operand)
            value.type_operand = resolve(*value.type_operand);
        if (value.result_type)
            value.result_type = resolve(*value.result_type);
        if (value.kind == ConstantExpression::Kind::Aggregate)
            value.aggregate_type = resolve(value.aggregate_type);
        for (auto &argument : value.argument_types)
            if (argument)
                argument = resolve(*argument);
        if (value.left)
            value.left = std::make_shared<const ConstantExpression>(self(*value.left, self));
        if (value.right)
            value.right = std::make_shared<const ConstantExpression>(self(*value.right, self));
        for (auto &element : value.elements)
            element = std::make_shared<const ConstantExpression>(self(*element, self));
        return value;
    };
    return TypeSubstitution(*types_, GenericBindings { })
        .constant(resolve_types(constants.resolve(expression), resolve_types));
}

void TypeSolution::bind(TypeId variable, TypeId type)
{
    bindings_.insert_or_assign(variable, type);
    resolved_.clear();
}

void TypeSolution::solve_constants()
{
    constants.solve();
    resolved_.clear();
}

TypeId TypeSolver::variable()
{
    HIRType type;
    type.kind = HIRType::Kind::Inference;
    return types_.intern(std::move(type));
}

void TypeSolver::equate(TypeId left, TypeId right, std::size_t origin)
{
    equations_.push_back({ left, right, origin });
}

void TypeSolver::coerce(TypeId source, TypeId target, std::size_t origin)
{
    equations_.push_back({ source, target, origin, true });
}

void TypeSolver::require_numeric(TypeId term, std::size_t origin, bool floating)
{
    requirements_.push_back({ term, origin,
        floating ? HIRTypeConstraint::Kind::Floating : HIRTypeConstraint::Kind::Numeric,
        std::nullopt });
}

void TypeSolver::require_integer(TypeId term, std::size_t origin)
{
    requirements_.push_back({ term, origin, HIRTypeConstraint::Kind::Integer, std::nullopt });
}

void TypeSolver::require_pointer(TypeId term, std::size_t origin)
{
    requirements_.push_back({ term, origin, HIRTypeConstraint::Kind::Pointer, std::nullopt });
}

void TypeSolver::require_nil_compatible(TypeId term, std::size_t origin)
{
    requirements_.push_back({ term, origin, HIRTypeConstraint::Kind::NilCompatible, std::nullopt });
}

void TypeSolver::require_equality_comparable(TypeId left, TypeId right, std::size_t origin)
{
    requirements_.push_back({ left, origin, HIRTypeConstraint::Kind::EqualityComparable, right });
}

TypeSolution TypeSolver::unify() const
{
    TypeSolution solution(types_);
    solution.constants = constants;
    const auto kind = [&](TypeId id) { return types_.records[id].kind; };
    const auto occurs = [&](TypeId variable, TypeId term) {
        std::unordered_set<TypeId> visited;
        const auto visit = [&](TypeId id, const auto &self) -> bool {
            id = solution.resolve(id);
            if (id == variable)
                return true;
            if (!visited.insert(id).second)
                return false;
            return std::ranges::any_of(
                types_.records[id].arguments, [&](const GenericArgument &arg) {
                    return arg.is_type() && self(arg.type_id(), self);
                });
        };
        return visit(term, visit);
    };
    const auto add_constraint
        = [&](HIRTypeConstraint::Kind kind, TypeId left, TypeId right, std::size_t origin) {
              solution.constraints.add(kind, solution.resolve(left), solution.resolve(right),
                  origins.at(origin), types_);
          };
    const auto unify
        = [&](TypeId left, TypeId right, std::size_t origin, const auto &self) -> void {
        left = solution.resolve(left);
        right = solution.resolve(right);
        if (left == right || kind(left) == HIRType::Kind::Never
            || kind(right) == HIRType::Kind::Never)
            return;
        if (kind(left) == HIRType::Kind::Inference || kind(right) == HIRType::Kind::Inference) {
            if (kind(right) == HIRType::Kind::Inference)
                std::swap(left, right);
            if (occurs(left, right))
                solution.errors.push_back(
                    { origins.at(origin), TypeConstraintError::Kind::Conflict, left, right });
            else
                solution.bind(left, right);
            return;
        }
        const auto &a = types_.records[left];
        const auto &b = types_.records[right];
        if (a.parameter || b.parameter || a.kind == HIRType::Kind::Common
            || b.kind == HIRType::Kind::Common) {
            add_constraint(HIRTypeConstraint::Kind::Equal, left, right, origin);
            return;
        }
        if (a.kind != b.kind || a.read_only != b.read_only || a.c_variadic != b.c_variadic
            || a.symbol != b.symbol || a.effect_declaration != b.effect_declaration
            || (!a.symbol && !a.effect_declaration && a.name != b.name)
            || a.arguments.size() != b.arguments.size()) {
            solution.errors.push_back(
                { origins.at(origin), TypeConstraintError::Kind::Conflict, left, right });
            return;
        }
        if (a.array_length && b.array_length)
            solution.constants.equate(*a.array_length, *b.array_length, origin);
        for (std::size_t i = 0; i < a.arguments.size(); ++i) {
            const auto x = a.arguments[i];
            const auto y = b.arguments[i];
            if (x.is_type() != y.is_type())
                solution.errors.push_back(
                    { origins.at(origin), TypeConstraintError::Kind::Conflict, left, right });
            else if (x.is_type())
                self(x.type_id(), y.type_id(), origin, self);
            else
                solution.constants.equate(x.constant(), y.constant(), origin);
        }
    };
    // Preserve the complete conversion operands when structural inference fails.
    const auto unify_conversion = [&](TypeId left, TypeId right, const Equation &equation) {
        const auto first_error = solution.errors.size();
        unify(left, right, equation.origin, unify);
        for (auto i = first_error; i < solution.errors.size(); ++i) {
            auto &error = solution.errors[i];
            if (error.kind == TypeConstraintError::Kind::Conflict) {
                error.kind = TypeConstraintError::Kind::NotConvertible;
                error.subject = equation.left;
                error.other = equation.right;
            }
        }
    };
    for (const auto &equation : equations_)
        if (!equation.coercion)
            unify(equation.left, equation.right, equation.origin, unify);

    // Product shape supplies component contexts before initializer conversions.
    for (const auto &equation : equations_) {
        if (!equation.coercion)
            continue;
        const auto left = solution.resolve(equation.left);
        const auto right = solution.resolve(equation.right);
        if (kind(left) == HIRType::Kind::Tuple && kind(right) == HIRType::Kind::Tuple)
            unify_conversion(left, right, equation);
    }

    // Exact signature evidence precedes conversions and literal defaulting.
    std::unordered_set<TypeId> unknown_arguments;
    for (const auto variable : argument_variables) {
        const auto resolved = solution.resolve(variable);
        if (kind(resolved) == HIRType::Kind::Inference)
            unknown_arguments.insert(resolved);
    }
    std::vector<Equation> inference;
    for (const auto &equation : equations_) {
        if (!equation.coercion || conversion_sources.contains(equation.left))
            continue;
        const auto source = solution.resolve(equation.left);
        const auto target = solution.resolve(equation.right);
        if ((unknown_arguments.contains(target) && kind(source) != HIRType::Kind::Inference
                && kind(source) != HIRType::Kind::Common)
            || (unknown_arguments.contains(source) && kind(target) != HIRType::Kind::Inference
                && kind(target) != HIRType::Kind::Common))
            inference.push_back({ source, target, equation.origin });
    }
    for (const auto &equation : inference)
        unify(equation.left, equation.right, equation.origin, unify);
    // Establish signature contexts before selecting a constant's conversion or default.
    std::vector<const Equation *> conversions;
    for (const auto &equation : equations_)
        if (equation.coercion && !conversion_sources.contains(equation.left))
            conversions.push_back(&equation);
    for (const auto &equation : equations_)
        if (equation.coercion && conversion_sources.contains(equation.left))
            conversions.push_back(&equation);
    for (const auto *conversion : conversions) {
        const auto &equation = *conversion;
        auto source = solution.resolve(equation.left);
        auto target = solution.resolve(equation.right);
        if (const auto alternative = conversion_sources.find(equation.left);
            alternative != conversion_sources.end() && kind(target) == HIRType::Kind::Inference) {
            for (const auto &requirement : requirements_) {
                if (requirement.kind != HIRTypeConstraint::Kind::EqualityComparable)
                    continue;
                const auto left = solution.resolve(requirement.term);
                const auto right = solution.resolve(*requirement.right);
                const auto other = left == target ? right : right == target ? left : target;
                if (types_.implicitly_convertible(alternative->second, other)) {
                    unify(target, other, equation.origin, unify);
                    target = solution.resolve(target);
                }
            }
        }
        if (const auto alternative = conversion_sources.find(equation.left);
            alternative != conversion_sources.end() && kind(target) == kind(alternative->second)) {
            source = alternative->second;
            solution.bind(equation.left, source);
        }
        const auto &a = types_.records[source];
        const auto &b = types_.records[target];
        if ((a.kind == HIRType::Kind::Inference || b.kind == HIRType::Kind::Inference)
            && a.kind != HIRType::Kind::Common && b.kind != HIRType::Kind::Common) {
            unify_conversion(source, target, equation);
            continue;
        }
        if (a.kind == HIRType::Kind::Pointer && b.kind == HIRType::Kind::Slice
            && (!a.read_only || b.read_only)) {
            const auto &pointee = types_.records[a.arguments.front().type_id()];
            if (pointee.kind == HIRType::Kind::Array) {
                unify_conversion(
                    pointee.arguments.front().type_id(), b.arguments.front().type_id(), equation);
                continue;
            }
        }
        if (a.kind == b.kind && (a.kind == HIRType::Kind::Pointer || a.kind == HIRType::Kind::Slice)
            && (!a.read_only || b.read_only)) {
            // A valid directed conversion does not equate its component types.
            if (types_.implicitly_convertible(source, target))
                continue;
            unify_conversion(
                a.arguments.front().type_id(), b.arguments.front().type_id(), equation);
            continue;
        }
        if (a.kind == b.kind && a.symbol == b.symbol && a.effect_declaration == b.effect_declaration
            && a.parameter == b.parameter && a.name == b.name && a.kind != HIRType::Kind::Common)
            unify_conversion(source, target, equation);
        else
            add_constraint(HIRTypeConstraint::Kind::Convertible, source, target, equation.origin);
    }
    std::set<std::pair<TypeId, TypeId>> contextualized;
    TypeAnalysis contextual_types(types_);
    const auto contextualize = [&](TypeId term, TypeId context, const auto &self) -> void {
        const auto value = solution.resolve(term);
        context = solution.resolve(context);
        if (!contextual_types.inspect(value).inference
            || !contextualized.emplace(value, context).second)
            return;
        if (kind(value) == HIRType::Kind::Inference) {
            if (kind(context) != HIRType::Kind::Inference && !occurs(value, context))
                solution.bind(value, context);
        } else if (kind(value) == HIRType::Kind::Common) {
            const auto &arguments = types_.records[value].arguments;
            const auto a = solution.resolve(arguments[0].type_id());
            const auto b = solution.resolve(arguments[1].type_id());
            self(a, kind(b) == HIRType::Kind::Inference ? context : b, self);
            self(b, kind(a) == HIRType::Kind::Inference ? context : a, self);
        }
    };
    for (const auto &equation : equations_) {
        contextualize(equation.left, equation.right, contextualize);
        contextualize(equation.right, equation.left, contextualize);
    }
    for (const auto &requirement : requirements_) {
        if (requirement.kind != HIRTypeConstraint::Kind::EqualityComparable)
            continue;
        const auto select_conversion = [&](TypeId term, TypeId other) {
            const auto alternative = conversion_sources.find(term);
            if (alternative != conversion_sources.end()
                && types_.implicitly_convertible(alternative->second, solution.resolve(other)))
                solution.bind(term, alternative->second);
        };
        select_conversion(requirement.term, *requirement.right);
        select_conversion(*requirement.right, requirement.term);
    }
    // Equality relates ordered operands without equating their types. Only
    // primitive contexts constrain unresolved literal/pointer operands here.
    for (const auto &requirement : requirements_) {
        if (requirement.kind != HIRTypeConstraint::Kind::EqualityComparable)
            continue;
        const auto left = solution.resolve(requirement.term);
        const auto right = solution.resolve(*requirement.right);
        const auto context = [&](TypeId value, TypeId other) {
            if (types_.integer_type(other) || types_.float_type(other)
                || types_.records[other].kind == HIRType::Kind::Pointer)
                contextualize(value, other, contextualize);
        };
        context(left, right);
        context(right, left);
        if (!instances_
            || (!contextual_types.inspect(solution.resolve(left)).inference
                && !contextual_types.inspect(solution.resolve(right)).inference))
            continue;
        const auto bound = instances_->equality_bound(types_, solution.resolve(right));
        if (!bound)
            continue;
        const auto matches = instances_->find(types_, bound, solution.resolve(left));
        if (matches.size() != 1)
            continue;
        const auto &match = matches.front();
        const auto &instance = instances_->entries[match.instance];
        GenericBindings bindings;
        for (std::size_t i = 0; i < instance.parameters.size(); ++i)
            bindings.bind(instance.parameters[i].symbol, match.arguments[i]);
        TypeSubstitution substitution(types_, std::move(bindings));
        const auto target = substitution.apply(instance.target_type);
        const auto interface = substitution.apply(instance.interface_type);
        unify(left, target, requirement.origin, unify);
        unify(right, types_.records[interface].arguments.front().type_id(), requirement.origin,
            unify);
    }
    solution.solve_constants();
    for (const auto origin : solution.constants.conflicts)
        solution.errors.push_back(
            { origins.at(origin), TypeConstraintError::Kind::ConstantConflict });
    return solution;
}

TypeSolution TypeSolver::solve_constraints(
    TypeSolution solution, TypeId default_integer, bool finalize) const
{
    if (!solution.errors.empty())
        return solution;
    if (finalize && default_float)
        for (const auto &requirement : requirements_)
            if (requirement.kind == HIRTypeConstraint::Kind::Floating
                && types_.records[solution.resolve(requirement.term)].kind
                    == HIRType::Kind::Inference)
                solution.bind(solution.resolve(requirement.term), *default_float);
    if (finalize)
        for (const auto &requirement : requirements_) {
            const auto resolved = solution.resolve(requirement.term);
            if (types_.records[resolved].kind == HIRType::Kind::Inference
                && (requirement.kind == HIRTypeConstraint::Kind::Integer
                    || requirement.kind == HIRTypeConstraint::Kind::Numeric))
                solution.bind(resolved, default_integer);
        }
    TypeConstraints pending;
    for (const auto &constraint : solution.constraints.entries())
        pending.add(constraint.kind, solution.resolve(constraint.left),
            constraint.right ? std::optional { solution.resolve(*constraint.right) } : std::nullopt,
            constraint.origins, types_);
    for (const auto &requirement : requirements_)
        pending.add(requirement.kind, solution.resolve(requirement.term),
            requirement.right ? std::optional { solution.resolve(*requirement.right) }
                              : std::nullopt,
            origins.at(requirement.origin), types_);
    solution.constraints = { };
    TypeAnalysis analysis(types_);
    const auto contains_pending_computation = [&](TypeId type, const auto &self) -> bool {
        type = types_.resolve_alias(type);
        if (types_.records[type].kind == HIRType::Kind::Common && analysis.inspect(type).inference)
            return true;
        return std::ranges::any_of(
            types_.records[type].arguments, [&](const GenericArgument &argument) {
                return argument.is_type() && self(argument.type_id(), self);
            });
    };
    std::unordered_map<TypeId, std::size_t> failures;
    for (const auto &constraint : pending.entries()) {
        // Each semantic requirement is checked once; diagnostics retain all origins.
        auto failure = analysis.inspect(constraint.left).failed_common;
        if (!failure && constraint.right)
            failure = analysis.inspect(*constraint.right).failed_common;
        if (!failure && constraint.kind == HIRTypeConstraint::Kind::EqualityComparable
            && equality_kind(types_, constraint.left, constraint.left) == EqualityKind::Intrinsic
            && equality_kind(types_, *constraint.right, *constraint.right)
                == EqualityKind::Intrinsic)
            failure = analysis.inspect(types_.common_type(constraint.left, *constraint.right))
                          .failed_common;
        const auto valid
            = failure ? std::optional<bool> { false } : constraint.satisfied(types_, instances_);
        if (valid == true)
            continue;
        const bool pending_computation
            = contains_pending_computation(constraint.left, contains_pending_computation)
            || (constraint.right
                && contains_pending_computation(*constraint.right, contains_pending_computation));
        if (!valid && pending_computation) {
            solution.constraints.add(
                constraint.kind, constraint.left, constraint.right, constraint.origins, types_);
            continue;
        }
        const bool inference = analysis.inspect(constraint.left).inference
            || (constraint.right && analysis.inspect(*constraint.right).inference);
        const bool rigid_equality = constraint.kind == HIRTypeConstraint::Kind::EqualityComparable
            && (analysis.inspect(constraint.left).dependent
                || (constraint.right && analysis.inspect(*constraint.right).dependent));
        if (!valid && (!finalize || !inference || rigid_equality)) {
            solution.constraints.add(
                constraint.kind, constraint.left, constraint.right, constraint.origins, types_);
            continue;
        }
        if (failure) {
            const auto [found, inserted] = failures.try_emplace(*failure, solution.errors.size());
            if (inserted)
                solution.errors.push_back(
                    { constraint.origins, TypeConstraintError::Kind::NoCommonType, failure });
            else {
                auto &sources = solution.errors[found->second].origins;
                for (const auto &span : constraint.origins)
                    if (std::ranges::none_of(sources, [&](const SourceSpan &source) {
                            return source.file_index == span.file_index
                                && source.begin_offset == span.begin_offset
                                && source.end_offset == span.end_offset;
                        }))
                        sources.push_back(span);
            }
            continue;
        }
        const auto kind = constraint.kind == HIRTypeConstraint::Kind::Integer
            ? TypeConstraintError::Kind::NonInteger
            : constraint.kind == HIRTypeConstraint::Kind::Numeric
            ? TypeConstraintError::Kind::NonNumeric
            : constraint.kind == HIRTypeConstraint::Kind::Floating
            ? TypeConstraintError::Kind::NonFloating
            : constraint.kind == HIRTypeConstraint::Kind::Pointer
            ? (valid ? TypeConstraintError::Kind::NonPointer
                     : TypeConstraintError::Kind::UndeterminedPointer)
            : constraint.kind == HIRTypeConstraint::Kind::NilCompatible
            ? (valid ? TypeConstraintError::Kind::NonNilCompatible
                     : TypeConstraintError::Kind::UndeterminedNilCompatible)
            : constraint.kind == HIRTypeConstraint::Kind::EqualityComparable
            ? (valid ? TypeConstraintError::Kind::NonEqualityComparable
                     : TypeConstraintError::Kind::UndeterminedEqualityComparable)
            : constraint.kind == HIRTypeConstraint::Kind::Convertible
            ? TypeConstraintError::Kind::NotConvertible
            : TypeConstraintError::Kind::Conflict;
        solution.errors.push_back({ constraint.origins, kind, constraint.left, constraint.right });
    }
    return solution;
}

} // namespace ryo::compiler
