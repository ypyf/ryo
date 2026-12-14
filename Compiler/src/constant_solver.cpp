#include <ryo/compiler/constant_solver.hpp>

#include <algorithm>

namespace ryo::compiler {

ConstantExpression ConstantSolver::variable() { return ConstantExpression::variable(next_++); }

void ConstantSolver::equate(ConstantExpression left, ConstantExpression right, std::size_t origin)
{
    equations_.push_back({ std::move(left), std::move(right), origin });
}

ConstantExpression ConstantSolver::resolve(const ConstantExpression &expression) const
{
    if (expression.kind == ConstantExpression::Kind::Variable) {
        if (const auto found = bindings_.find(expression.parameter); found != bindings_.end())
            return resolve(found->second);
    }
    auto result = expression;
    if (result.left)
        result.left = std::make_shared<const ConstantExpression>(resolve(*result.left));
    if (result.right)
        result.right = std::make_shared<const ConstantExpression>(resolve(*result.right));
    for (auto &element : result.elements)
        element = std::make_shared<const ConstantExpression>(resolve(*element));
    return substitute_constant(result, { });
}

void ConstantSolver::solve()
{
    const auto occurs
        = [&](std::uint32_t id, const ConstantExpression &value, const auto &self) -> bool {
        return (value.kind == ConstantExpression::Kind::Variable && value.parameter == id)
            || (value.left && self(id, *value.left, self))
            || (value.right && self(id, *value.right, self))
            || std::ranges::any_of(
                value.elements, [&](const auto &element) { return self(id, *element, self); });
    };
    bool changed;
    do {
        changed = false;
        for (const auto &equation : equations_) {
            auto a = resolve(equation.left);
            auto b = resolve(equation.right);
            if (a == b)
                continue;
            if (b.kind == ConstantExpression::Kind::Variable)
                std::swap(a, b);
            if (a.kind == ConstantExpression::Kind::Variable && !occurs(a.parameter, b, occurs)) {
                bindings_.insert_or_assign(a.parameter, b);
                changed = true;
            }
        }
    } while (changed);
    unresolved.clear();
    conflicts.clear();
    for (const auto &equation : equations_) {
        const auto a = resolve(equation.left);
        const auto b = resolve(equation.right);
        if (a == b)
            continue;
        if (!a.dependent() && !b.dependent())
            conflicts.push_back(equation.origin);
        else
            unresolved.push_back({ a, b, equation.origin });
    }
}

} // namespace ryo::compiler
