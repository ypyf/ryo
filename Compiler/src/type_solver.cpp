#include <ryo/compiler/type_solver.hpp>

#include <algorithm>
#include <cassert>
#include <utility>

namespace ryo::compiler {

bool TypeTerm::dependent() const
{
    if (kind == Kind::Parameter || kind == Kind::Variable
        || (array_length && array_length->dependent()))
        return true;
    return std::ranges::any_of(arguments, [](const GenericTerm &argument) {
        const auto *type = std::get_if<TypeTerm>(&argument.value);
        return type ? type->dependent() : std::get<ConstantExpression>(argument.value).dependent();
    });
}

std::optional<TypeTerm> TypeSolution::common_type_failure(const TypeTerm &term) const
{
    auto resolved = resolve(term);
    for (const auto &argument : resolved.arguments)
        if (const auto *type = std::get_if<TypeTerm>(&argument.value))
            if (const auto failure = common_type_failure(*type))
                return failure;
    // Successful computations have already normalized to their result type.
    if (resolved.kind == TypeTerm::Kind::Common && !resolved.dependent())
        return resolved;
    return std::nullopt;
}

TypeTerm TypeSolution::resolve(const TypeTerm &term) const
{
    if (term.kind == TypeTerm::Kind::Variable && term.variable < bindings.size()
        && bindings[term.variable].has_value())
        return resolve(*bindings[term.variable]);
    auto result = term;
    for (auto &argument : result.arguments) {
        if (const auto *type = std::get_if<TypeTerm>(&argument.value))
            argument = resolve(*type);
        else
            argument = constants.resolve(std::get<ConstantExpression>(argument.value));
    }
    if (result.array_length)
        result.array_length = constants.resolve(*result.array_length);
    if (result.kind == TypeTerm::Kind::Common) {
        const auto &a = std::get<TypeTerm>(result.arguments[0].value);
        const auto &b = std::get<TypeTerm>(result.arguments[1].value);
        if (a == b || b.kind == TypeTerm::Kind::Never)
            return a;
        if (a.kind == TypeTerm::Kind::Never)
            return b;
        if (a.kind == TypeTerm::Kind::Symbol && b.kind == TypeTerm::Kind::Symbol
            && integer_types.contains(a.symbol) && integer_types.contains(b.symbol))
            if (const auto common = ConstantIntegerType::common(
                    integer_types.at(a.symbol), integer_types.at(b.symbol)))
                for (const auto &[symbol, type] : integer_types)
                    if (type == *common)
                        return TypeSolver::symbol(symbol);
    }
    return result;
}

TypeTerm TypeSolver::variable()
{
    TypeTerm result;
    result.variable = variable_count_++;
    return result;
}

TypeTerm TypeSolver::parameter(std::size_t identity)
{
    assert(identity != 0);
    return { TypeTerm::Kind::Parameter, 0, identity, { } };
}

TypeTerm TypeSolver::symbol(std::size_t identity, std::vector<GenericTerm> arguments)
{
    assert(identity != 0);
    return { TypeTerm::Kind::Symbol, 0, identity, std::move(arguments) };
}

TypeTerm TypeSolver::pointer(TypeTerm pointee)
{
    return { TypeTerm::Kind::Pointer, 0, 0, { std::move(pointee) } };
}

TypeTerm TypeSolver::slice(TypeTerm element)
{
    return { TypeTerm::Kind::Slice, 0, 0, { std::move(element) } };
}

TypeTerm TypeSolver::array(TypeTerm element, ConstantExpression length)
{
    TypeTerm result { TypeTerm::Kind::Array, 0, 0, { std::move(element) } };
    result.array_length = std::move(length);
    return result;
}

TypeTerm TypeSolver::common(TypeTerm left, TypeTerm right)
{
    return { TypeTerm::Kind::Common, 0, 0, { std::move(left), std::move(right) } };
}

TypeTerm TypeSolver::unit() { return { TypeTerm::Kind::Unit, 0, 0, { } }; }

TypeTerm TypeSolver::never() { return { TypeTerm::Kind::Never, 0, 0, { } }; }

void TypeSolver::equate(TypeTerm left, TypeTerm right, std::size_t origin)
{
    equations_.push_back({ std::move(left), std::move(right), origin });
}

void TypeSolver::coerce(TypeTerm source, TypeTerm target, std::size_t origin)
{
    equations_.push_back({ std::move(source), std::move(target), origin, true });
}

void TypeSolver::require_integer(TypeTerm term, std::size_t origin)
{
    requirements_.push_back({ std::move(term), origin, Requirement::Kind::Integer });
}

void TypeSolver::require_pointer(TypeTerm term, std::size_t origin)
{
    requirements_.push_back({ std::move(term), origin, Requirement::Kind::Pointer });
}

void TypeSolver::require_equality_comparable(TypeTerm term, std::size_t origin)
{
    requirements_.push_back({ std::move(term), origin, Requirement::Kind::EqualityComparable });
}

TypeSolution TypeSolver::unify() const
{
    TypeSolution solution;
    solution.bindings.resize(variable_count_);
    solution.constants = constants;
    solution.integer_types = integer_types;

    const auto occurs = [&](std::size_t variable, const TypeTerm &term, const auto &self) -> bool {
        const auto resolved = solution.resolve(term);
        if (resolved.kind == TypeTerm::Kind::Variable)
            return resolved.variable == variable;
        return std::ranges::any_of(resolved.arguments, [&](const GenericTerm &argument) {
            const auto *type = std::get_if<TypeTerm>(&argument.value);
            return type && self(variable, *type, self);
        });
    };
    const auto has_parameter = [](const TypeTerm &term) {
        return term.kind == TypeTerm::Kind::Parameter || term.kind == TypeTerm::Kind::Common;
    };
    const auto add_constraint = [&](TypeConstraint::Kind kind, const TypeTerm &left,
                                    const TypeTerm &right, std::size_t origin) {
        solution.constraints.push_back(
            { kind, solution.resolve(left), solution.resolve(right), origin });
    };

    const auto unify = [&](const TypeTerm &left, const TypeTerm &right, std::size_t origin,
                           const auto &self) -> void {
        const auto a = solution.resolve(left);
        const auto b = solution.resolve(right);
        if (a.kind == TypeTerm::Kind::Never || b.kind == TypeTerm::Kind::Never)
            return;
        if (a.kind == TypeTerm::Kind::Variable) {
            if (b.kind != TypeTerm::Kind::Variable || a.variable != b.variable) {
                if (occurs(a.variable, b, occurs))
                    solution.errors.push_back({ origin, TypeConstraintError::Kind::Conflict });
                else
                    solution.bindings[a.variable] = b;
            }
            return;
        }
        if (b.kind == TypeTerm::Kind::Variable) {
            if (occurs(b.variable, a, occurs))
                solution.errors.push_back({ origin, TypeConstraintError::Kind::Conflict });
            else
                solution.bindings[b.variable] = a;
            return;
        }

        // Declared parameters are rigid inside a template. If an equation cannot
        // be decided without choosing a parameter's future type, preserve it as
        // a constraint instead of binding or equating the parameters.
        if (has_parameter(a) || has_parameter(b)) {
            if (a != b)
                add_constraint(TypeConstraint::Kind::Equal, a, b, origin);
            return;
        }
        if (a.kind != b.kind || a.symbol != b.symbol || a.arguments.size() != b.arguments.size()) {
            solution.errors.push_back({ origin, TypeConstraintError::Kind::Conflict });
            return;
        }
        if (a.array_length && b.array_length)
            solution.constants.equate(*a.array_length, *b.array_length, origin);
        for (std::size_t index = 0; index < a.arguments.size(); ++index) {
            const auto &x = a.arguments[index].value;
            const auto &y = b.arguments[index].value;
            if (x.index() != y.index())
                solution.errors.push_back({ origin, TypeConstraintError::Kind::Conflict });
            else if (const auto *type = std::get_if<TypeTerm>(&x))
                self(*type, std::get<TypeTerm>(y), origin, self);
            else
                solution.constants.equate(
                    std::get<ConstantExpression>(x), std::get<ConstantExpression>(y), origin);
        }
    };

    // Bind inference variables first. Coercions preserve independently known types.
    for (const auto &equation : equations_)
        if (!equation.coercion)
            unify(equation.left, equation.right, equation.origin, unify);
    // Signature inference uses all known argument and result types as exact
    // evidence before value conversions are checked. This keeps inference
    // independent of argument order; explicit type arguments allow widening.
    std::unordered_set<std::size_t> unknown_arguments;
    for (const auto variable : argument_variables) {
        const auto resolved = solution.resolve({ TypeTerm::Kind::Variable, variable, 0, { } });
        if (resolved.kind == TypeTerm::Kind::Variable)
            unknown_arguments.insert(resolved.variable);
    }
    std::vector<Equation> inference;
    for (const auto &equation : equations_) {
        if (!equation.coercion)
            continue;
        const auto source = solution.resolve(equation.left);
        const auto target = solution.resolve(equation.right);
        if ((target.kind == TypeTerm::Kind::Variable && unknown_arguments.contains(target.variable)
                && source.kind != TypeTerm::Kind::Variable && source.kind != TypeTerm::Kind::Common)
            || (source.kind == TypeTerm::Kind::Variable
                && unknown_arguments.contains(source.variable)
                && target.kind != TypeTerm::Kind::Variable
                && target.kind != TypeTerm::Kind::Common))
            inference.push_back({ source, target, equation.origin });
    }
    for (const auto &equation : inference)
        unify(equation.left, equation.right, equation.origin, unify);
    for (const auto &equation : equations_) {
        if (!equation.coercion)
            continue;
        const auto source = solution.resolve(equation.left);
        const auto target = solution.resolve(equation.right);
        if ((source.kind == TypeTerm::Kind::Variable || target.kind == TypeTerm::Kind::Variable)
            && source.kind != TypeTerm::Kind::Common && target.kind != TypeTerm::Kind::Common) {
            unify(source, target, equation.origin, unify);
            continue;
        }
        if (source.kind == TypeTerm::Kind::Pointer && source.arguments.size() == 1
            && target.kind == TypeTerm::Kind::Slice && target.arguments.size() == 1) {
            const auto &pointee = std::get<TypeTerm>(source.arguments.front().value);
            if (pointee.kind == TypeTerm::Kind::Array && pointee.arguments.size() == 1) {
                unify(std::get<TypeTerm>(pointee.arguments.front().value),
                    std::get<TypeTerm>(target.arguments.front().value), equation.origin, unify);
                continue;
            }
        }
        // Structural type matching still infers nested type and value arguments.
        if (source.kind == target.kind && source.symbol == target.symbol
            && source.kind != TypeTerm::Kind::Common)
            unify(source, target, equation.origin, unify);
        else
            add_constraint(TypeConstraint::Kind::Convertible, source, target, equation.origin);
    }
    // Operand context resolves unknown expression types before defaulting.
    // Declared parameters and independently typed operands remain rigid.
    const auto contextualize
        = [&](const TypeTerm &term, const TypeTerm &context, const auto &self) -> void {
        const auto value = solution.resolve(term);
        if (value.kind == TypeTerm::Kind::Variable) {
            if (context.kind != TypeTerm::Kind::Variable
                && !occurs(value.variable, context, occurs))
                solution.bindings[value.variable] = context;
        } else if (value.kind == TypeTerm::Kind::Common) {
            const auto a = solution.resolve(std::get<TypeTerm>(value.arguments[0].value));
            const auto b = solution.resolve(std::get<TypeTerm>(value.arguments[1].value));
            self(a, b.kind == TypeTerm::Kind::Variable ? context : b, self);
            self(b, a.kind == TypeTerm::Kind::Variable ? context : a, self);
        }
    };
    for (const auto &equation : equations_) {
        contextualize(equation.left, solution.resolve(equation.right), contextualize);
        contextualize(equation.right, solution.resolve(equation.left), contextualize);
    }
    solution.constants.solve();
    for (const auto origin : solution.constants.conflicts)
        solution.errors.push_back({ origin, TypeConstraintError::Kind::Conflict });
    return solution;
}

TypeSolution TypeSolver::solve_constraints(TypeSolution solution,
    const std::unordered_set<std::size_t> &integer_symbols, std::size_t default_integer_symbol,
    bool finalize) const
{
    assert(default_integer_symbol != 0);
    // Finalize literal defaults before checking computations that consume them.
    if (finalize)
        for (const auto &requirement : requirements_) {
            const auto resolved = solution.resolve(requirement.term);
            if (resolved.kind == TypeTerm::Kind::Variable
                && requirement.kind == Requirement::Kind::Integer)
                solution.bindings[resolved.variable] = symbol(default_integer_symbol);
        }
    const auto reject_failed_computation = [&](const TypeTerm &term, std::size_t origin) {
        const auto failure = solution.common_type_failure(term);
        if (!failure)
            return false;
        if (std::ranges::none_of(solution.errors, [&](const TypeConstraintError &error) {
                return error.kind == TypeConstraintError::Kind::NoCommonType
                    && error.origin == origin && error.subject == failure;
            }))
            solution.errors.push_back({ origin, TypeConstraintError::Kind::NoCommonType, failure });
        return true;
    };
    for (const auto &requirement : requirements_) {
        const auto resolved = solution.resolve(requirement.term);
        if (reject_failed_computation(resolved, requirement.origin))
            continue;
        if (resolved.kind == TypeTerm::Kind::Never)
            continue;
        if (resolved.kind == TypeTerm::Kind::Variable) {
            if (finalize && requirement.kind != Requirement::Kind::Integer) {
                solution.errors.push_back({ requirement.origin,
                    requirement.kind == Requirement::Kind::Pointer
                        ? TypeConstraintError::Kind::UndeterminedPointer
                        : TypeConstraintError::Kind::UndeterminedEqualityComparable });
            }
            continue;
        }
        if (resolved.kind == TypeTerm::Kind::Parameter || resolved.kind == TypeTerm::Kind::Common) {
            const auto kind = requirement.kind == Requirement::Kind::Integer
                ? TypeConstraint::Kind::Integer
                : requirement.kind == Requirement::Kind::Pointer
                ? TypeConstraint::Kind::Pointer
                : TypeConstraint::Kind::EqualityComparable;
            solution.constraints.push_back({ kind, resolved, { }, requirement.origin });
            continue;
        }

        switch (requirement.kind) {
        case Requirement::Kind::Integer:
            if (resolved.kind != TypeTerm::Kind::Symbol
                || !integer_symbols.contains(resolved.symbol))
                solution.errors.push_back(
                    { requirement.origin, TypeConstraintError::Kind::NonInteger });
            break;
        case Requirement::Kind::Pointer:
            if (resolved.kind != TypeTerm::Kind::Pointer)
                solution.errors.push_back(
                    { requirement.origin, TypeConstraintError::Kind::NonPointer });
            break;
        case Requirement::Kind::EqualityComparable:
            if (resolved.kind == TypeTerm::Kind::Slice)
                solution.errors.push_back(
                    { requirement.origin, TypeConstraintError::Kind::NonEqualityComparable });
            break;
        }
    }
    std::vector<TypeConstraint> remaining;
    for (auto constraint : solution.constraints) {
        constraint.left = solution.resolve(constraint.left);
        constraint.right = solution.resolve(constraint.right);
        const auto &a = constraint.left;
        const auto &b = constraint.right;
        const bool binary = constraint.kind == TypeConstraint::Kind::Equal
            || constraint.kind == TypeConstraint::Kind::Convertible;
        if (reject_failed_computation(a, constraint.origin)
            || (binary && reject_failed_computation(b, constraint.origin)))
            continue;
        if (a.dependent() || (binary && b.dependent())) {
            remaining.push_back(std::move(constraint));
            continue;
        }
        bool valid = a.kind == TypeTerm::Kind::Never;
        if (!valid)
            switch (constraint.kind) {
            case TypeConstraint::Kind::Equal:
                valid = a == b;
                break;
            case TypeConstraint::Kind::Convertible:
                valid = a == b
                    || (a.kind == TypeTerm::Kind::Symbol && b.kind == TypeTerm::Kind::Symbol
                        && integer_types.contains(a.symbol) && integer_types.contains(b.symbol)
                        && integer_types.at(a.symbol).converts_to(integer_types.at(b.symbol)));
                break;
            case TypeConstraint::Kind::Integer:
                valid = a.kind == TypeTerm::Kind::Symbol && integer_symbols.contains(a.symbol);
                break;
            case TypeConstraint::Kind::Pointer:
                valid = a.kind == TypeTerm::Kind::Pointer;
                break;
            case TypeConstraint::Kind::EqualityComparable:
                valid = a.kind != TypeTerm::Kind::Common && a.kind != TypeTerm::Kind::Slice;
                break;
            }
        if (!valid)
            solution.errors.push_back({ constraint.origin,
                constraint.kind == TypeConstraint::Kind::Integer
                    ? TypeConstraintError::Kind::NonInteger
                    : constraint.kind == TypeConstraint::Kind::Pointer
                    ? TypeConstraintError::Kind::NonPointer
                    : constraint.kind == TypeConstraint::Kind::EqualityComparable
                    ? TypeConstraintError::Kind::NonEqualityComparable
                    : TypeConstraintError::Kind::Conflict });
    }
    solution.constraints = std::move(remaining);
    return solution;
}

} // namespace ryo::compiler
