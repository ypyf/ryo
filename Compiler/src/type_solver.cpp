#include <ryo/compiler/type_solver.hpp>

#include <algorithm>
#include <cassert>
#include <utility>

namespace ryo::compiler {

TypeTerm TypeSolution::resolve(const TypeTerm &term) const
{
    if (term.kind == TypeTerm::Kind::Variable && term.variable < bindings.size()
        && bindings[term.variable].has_value())
        return resolve(*bindings[term.variable]);
    auto result = term;
    for (auto &argument : result.arguments)
        argument = resolve(argument);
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

TypeTerm TypeSolver::symbol(std::size_t identity, std::vector<TypeTerm> arguments)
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

TypeTerm TypeSolver::unit() { return { TypeTerm::Kind::Unit, 0, 0, { } }; }

TypeTerm TypeSolver::never() { return { TypeTerm::Kind::Never, 0, 0, { } }; }

void TypeSolver::equate(TypeTerm left, TypeTerm right, std::size_t origin)
{
    equations_.push_back({ std::move(left), std::move(right), origin });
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
    requirements_.push_back(
        { std::move(term), origin, Requirement::Kind::EqualityComparable });
}

TypeSolution TypeSolver::unify() const
{
    TypeSolution solution;
    solution.bindings.resize(variable_count_);

    const auto occurs = [&](std::size_t variable, const TypeTerm &term, const auto &self) -> bool {
        const auto resolved = solution.resolve(term);
        if (resolved.kind == TypeTerm::Kind::Variable)
            return resolved.variable == variable;
        return std::ranges::any_of(resolved.arguments,
            [&](const TypeTerm &argument) { return self(variable, argument, self); });
    };
    const auto has_parameter = [](const TypeTerm &term) {
        return term.kind == TypeTerm::Kind::Parameter;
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
            if (a.kind != b.kind || a.symbol != b.symbol)
                add_constraint(TypeConstraint::Kind::Equal, a, b, origin);
            return;
        }
        if (a.kind != b.kind || a.symbol != b.symbol
            || a.arguments.size() != b.arguments.size()) {
            solution.errors.push_back({ origin, TypeConstraintError::Kind::Conflict });
            return;
        }
        for (std::size_t index = 0; index < a.arguments.size(); ++index)
            self(a.arguments[index], b.arguments[index], origin, self);
    };

    for (const auto &equation : equations_)
        unify(equation.left, equation.right, equation.origin, unify);
    return solution;
}

TypeSolution TypeSolver::solve_constraints(TypeSolution solution,
    const std::unordered_set<std::size_t> &integer_symbols,
    std::size_t default_integer_symbol, bool finalize) const
{
    assert(default_integer_symbol != 0);
    for (const auto &requirement : requirements_) {
        const auto resolved = solution.resolve(requirement.term);
        if (resolved.kind == TypeTerm::Kind::Never)
            continue;
        if (resolved.kind == TypeTerm::Kind::Variable) {
            if (requirement.kind == Requirement::Kind::Integer) {
                if (finalize)
                    solution.bindings[resolved.variable] = symbol(default_integer_symbol);
            } else if (finalize) {
                solution.errors.push_back({ requirement.origin,
                    requirement.kind == Requirement::Kind::Pointer
                        ? TypeConstraintError::Kind::UndeterminedPointer
                        : TypeConstraintError::Kind::UndeterminedEqualityComparable });
            }
            continue;
        }
        if (resolved.kind == TypeTerm::Kind::Parameter) {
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
    return solution;
}

} // namespace ryo::compiler
