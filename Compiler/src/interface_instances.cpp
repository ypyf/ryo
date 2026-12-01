#include <ryo/compiler/interface_instances.hpp>
#include <ryo/compiler/type_solver.hpp>

namespace ryo::compiler {
namespace {
GenericBindings variables(TypeSolver &solver, const std::vector<GenericParameter> &parameters)
{
    GenericBindings result;
    for (const auto &parameter : parameters) {
        if (parameter.kind == GenericParameter::Kind::Type)
            result.types.emplace(parameter.symbol, solver.variable());
        else
            result.constants.emplace(parameter.symbol, solver.constants.variable());
    }
    return result;
}
bool unresolved(const ConstantExpression &value)
{
    return value.kind == ConstantExpression::Kind::Variable
        || (value.left && unresolved(*value.left)) || (value.right && unresolved(*value.right));
}
}

std::vector<InstanceMatch> InterfaceInstances::find(
    HIRTypeTable &types, std::optional<TypeId> interface_type, TypeId target_type) const
{
    std::vector<InstanceMatch> result;
    for (std::size_t index = 0; index < entries.size(); ++index) {
        const auto &entry = entries[index];
        TypeSolver solver(types);
        solver.origins.push_back({ entry.span });
        auto bindings = variables(solver, entry.parameters);
        TypeSubstitution substitution(types, bindings);
        if (interface_type)
            solver.equate(substitution.apply(entry.interface_type), *interface_type, 0);
        solver.equate(substitution.apply(entry.target_type), target_type, 0);
        const auto solution = solver.unify();
        if (!solution.errors.empty() || !solution.constraints.entries().empty()
            || !solution.constants.conflicts.empty() || !solution.constants.unresolved.empty())
            continue;
        InstanceMatch match { index, { } };
        for (const auto &parameter : entry.parameters) {
            if (parameter.kind == GenericParameter::Kind::Type) {
                const auto type = solution.resolve(bindings.types.at(parameter.symbol));
                if (TypeAnalysis(types).inspect(type).inference)
                    break;
                match.arguments.emplace_back(type);
            } else {
                const auto value
                    = solution.constants.resolve(bindings.constants.at(parameter.symbol));
                if (unresolved(value))
                    break;
                match.arguments.emplace_back(value);
            }
        }
        if (match.arguments.size() == entry.parameters.size())
            result.push_back(std::move(match));
    }
    return result;
}

bool InterfaceInstances::overlaps(HIRTypeTable &types, std::size_t left, std::size_t right) const
{
    TypeSolver solver(types);
    solver.origins.push_back({ entries[left].span, entries[right].span });
    TypeSubstitution a(types, variables(solver, entries[left].parameters));
    TypeSubstitution b(types, variables(solver, entries[right].parameters));
    solver.equate(a.apply(entries[left].interface_type), b.apply(entries[right].interface_type), 0);
    solver.equate(a.apply(entries[left].target_type), b.apply(entries[right].target_type), 0);
    const auto solution = solver.unify();
    return solution.errors.empty() && solution.constants.conflicts.empty();
}
} // namespace ryo::compiler
