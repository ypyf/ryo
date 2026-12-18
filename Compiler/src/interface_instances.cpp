#include <ryo/compiler/interface_instances.hpp>
#include <ryo/compiler/type_solver.hpp>

#include <set>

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

EqualityKind equality_kind(HIRTypeTable &types, TypeId left, TypeId right)
{
    const auto classify = [&](TypeId id) {
        const auto &type = types.records[types.resolve_alias(id)];
        if (type.parameter || type.kind == HIRType::Kind::Inference
            || type.kind == HIRType::Kind::Common)
            return EqualityKind::Deferred;
        if (type.kind == HIRType::Kind::Pointer || type.kind == HIRType::Kind::CFunction
            || type.kind == HIRType::Kind::Function || is_unit_type(type)
            || type.kind == HIRType::Kind::Never
            || (type.layout
                && (type.layout->scalar_boolean || type.layout->scalar_bits
                    || type.layout->pointer_sized)))
            return EqualityKind::Intrinsic;
        if ((type.kind == HIRType::Kind::Named && !type.effect_declaration
                && type.declaration_kind != TypeDecl::Kind::Interface)
            || type.kind == HIRType::Kind::Array || type.kind == HIRType::Kind::Slice
            || type.kind == HIRType::Kind::Tuple)
            return EqualityKind::Instance;
        return EqualityKind::Invalid;
    };
    const auto a = classify(left);
    const auto b = classify(right);
    if (a == EqualityKind::Deferred || b == EqualityKind::Deferred)
        return EqualityKind::Deferred;
    if (a == EqualityKind::Invalid || b == EqualityKind::Invalid)
        return EqualityKind::Invalid;
    if (a == EqualityKind::Intrinsic && b == EqualityKind::Intrinsic) {
        const auto common = types.common_type(left, right);
        if (types.records[common].kind == HIRType::Kind::Common)
            return TypeAnalysis(types).inspect(common).dependent ? EqualityKind::Deferred
                                                                 : EqualityKind::Invalid;
        return EqualityKind::Intrinsic;
    }
    return EqualityKind::Instance;
}

std::optional<TypeId> InterfaceInstances::equality_bound(HIRTypeTable &types, TypeId right) const
{
    if (!equality_interface)
        return std::nullopt;
    auto bound = types.records[*equality_interface];
    bound.arguments = { GenericArgument { right } };
    return types.intern(std::move(bound));
}

std::optional<bool> InterfaceInstances::equality_comparable(
    HIRTypeTable &types, TypeId left, TypeId right) const
{
    switch (equality_kind(types, left, right)) {
    case EqualityKind::Intrinsic:
        return true;
    case EqualityKind::Deferred:
        return std::nullopt;
    case EqualityKind::Instance: {
        if (!equality_interface)
            return false;
        std::set<std::pair<TypeId, TypeId>> active;
        const auto satisfies
            = [&](TypeId interface, TypeId target, const auto &self) -> std::optional<bool> {
            if (types.records[types.resolve_alias(interface)].kind == HIRType::Kind::Composition) {
                bool deferred = false;
                for (const auto term : types.interface_terms(interface)) {
                    const auto result = self(term, target, self);
                    if (result == false)
                        return false;
                    deferred |= !result.has_value();
                }
                return deferred ? std::nullopt : std::optional { true };
            }
            const auto &subject = types.records[types.resolve_alias(target)];
            if (subject.parameter || subject.kind == HIRType::Kind::Common
                || subject.kind == HIRType::Kind::Inference)
                return std::nullopt;
            const auto matches = find(types, interface, target);
            if (matches.size() != 1) {
                TypeAnalysis analysis(types);
                return analysis.inspect(interface).dependent || analysis.inspect(target).dependent
                    ? std::nullopt
                    : std::optional { false };
            }
            if (!active.emplace(interface, target).second)
                return true;
            const auto &match = matches.front();
            const auto &entry = entries[match.instance];
            GenericBindings bindings;
            for (std::size_t i = 0; i < entry.parameters.size(); ++i)
                bindings.bind(entry.parameters[i].symbol, match.arguments[i]);
            TypeSubstitution substitution(types, std::move(bindings));
            bool pending = false;
            for (std::size_t i = 0; i < entry.parameters.size(); ++i) {
                const auto &parameter = entry.parameters[i];
                if (parameter.kind != GenericParameter::Kind::Type || !parameter.constraint)
                    continue;
                const auto valid = self(
                    substitution.apply(*parameter.constraint), match.arguments[i].type_id(), self);
                if (valid == false)
                    return false;
                pending |= !valid.has_value();
            }
            active.erase({ interface, target });
            return pending ? std::nullopt : std::optional { true };
        };
        return satisfies(*equality_bound(types, right), left, satisfies);
    }
    case EqualityKind::Invalid:
        return false;
    }
    return false;
}

std::vector<InstanceMatch> InterfaceInstances::find(
    HIRTypeTable &types, std::optional<TypeId> interface_type, TypeId target_type) const
{
    std::vector<InstanceMatch> result;
    for (std::size_t index = 0; index < entries.size(); ++index) {
        const auto &entry = entries[index];
        if (interface_type
            && types.records[types.resolve_alias(*interface_type)].symbol
                != types.records[types.resolve_alias(entry.interface_type)].symbol)
            continue;
        const auto &target = types.records[types.resolve_alias(target_type)];
        const auto &pattern = types.records[types.resolve_alias(entry.target_type)];
        if (!target.parameter && target.kind != HIRType::Kind::Inference
            && target.kind != HIRType::Kind::Common
            && (target.kind != pattern.kind || target.symbol != pattern.symbol))
            continue;
        if (entry.parameters.empty()) {
            TypeAnalysis analysis(types);
            if (!analysis.inspect(target_type).dependent
                && (!interface_type || !analysis.inspect(*interface_type).dependent)) {
                if (types.equivalent(entry.target_type, target_type)
                    && (!interface_type || types.equivalent(entry.interface_type, *interface_type)))
                    result.push_back({ index, { } });
                continue;
            }
        }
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
                const auto value = solution.resolve(bindings.constants.at(parameter.symbol));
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
    if (types.records[types.resolve_alias(entries[left].interface_type)].symbol
        != types.records[types.resolve_alias(entries[right].interface_type)].symbol)
        return false;
    const auto &left_target = types.records[types.resolve_alias(entries[left].target_type)];
    const auto &right_target = types.records[types.resolve_alias(entries[right].target_type)];
    if (!left_target.parameter && !right_target.parameter
        && left_target.kind != HIRType::Kind::Inference
        && right_target.kind != HIRType::Kind::Inference
        && left_target.kind != HIRType::Kind::Common && right_target.kind != HIRType::Kind::Common
        && (left_target.kind != right_target.kind || left_target.symbol != right_target.symbol))
        return false;
    if (entries[left].parameters.empty() && entries[right].parameters.empty())
        return types.equivalent(entries[left].interface_type, entries[right].interface_type)
            && types.equivalent(entries[left].target_type, entries[right].target_type);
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
