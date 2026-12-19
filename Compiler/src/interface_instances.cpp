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

}

std::optional<TypeId> InterfaceInstances::equality_bound(HIRTypeTable &types, TypeId right) const
{
    if (!equality_interface)
        return std::nullopt;
    auto bound = types.records[*equality_interface];
    bound.arguments = { GenericArgument { right } };
    return types.intern(std::move(bound));
}

bool HIRInterfaceCall::valid_dispatch(const HIRTypeTable &types) const
{
    if (const auto *method = std::get_if<InterfaceMethodCall>(&dispatch)) {
        const auto &owner = method->owner;
        if (owner.subject >= types.records.size() || owner.interface >= types.records.size())
            return false;
        const auto &interface = types.records[owner.interface];
        return interface.declaration_kind == TypeDecl::Kind::Interface
            && method->method < interface.interface_methods.size();
    }
    return parameter_types.size() == 2 && generic_parameters.empty() && generic_arguments.empty()
        && !variadic_arity && uses_bounds.empty();
}

InterfaceEvidence InterfaceInstances::resolve_equality(
    HIRTypeTable &types, TypeId left, TypeId right) const
{
    enum class EqualityKind { Intrinsic, Instance, Deferred, Invalid };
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
        return DeferredEvidence { };
    if (a == EqualityKind::Invalid || b == EqualityKind::Invalid)
        return MissingEvidence { };
    if (a == EqualityKind::Intrinsic && b == EqualityKind::Intrinsic) {
        const auto common = TypeNormalizer(types).common(left, right);
        if (const auto *failure = std::get_if<FailedType>(&common))
            return MissingEvidence { failure->cause };
        if (const auto *resolved = std::get_if<ResolvedType>(&common))
            return IntrinsicEquality { resolved->type };
        return DeferredEvidence { };
    }
    if (auto bound = equality_bound(types, right))
        return resolve(types, Implements(left, *bound));
    return MissingEvidence { };
}

InterfaceEvidence InterfaceInstances::resolve(
    HIRTypeTable &types, Implements predicate, const InterfaceContext *context) const
{
    std::set<std::pair<TypeId, TypeId>> active;
    const auto satisfies = [&](Implements predicate, const auto &self) -> InterfaceEvidence {
        const auto [target, interface] = predicate;
        const auto &subject = types.records[types.resolve_alias(target)];
        if (subject.parameter && context) {
            if (context->assumed(predicate))
                return AssumedEvidence { };
            return MissingEvidence { };
        }
        if (subject.parameter || subject.kind == HIRType::Kind::Common
            || subject.kind == HIRType::Kind::Inference)
            return DeferredEvidence { };
        auto matches = find(types, interface, target);
        if (matches.size() != 1) {
            TypeAnalysis analysis(types);
            if (analysis.inspect(interface).dependent || analysis.inspect(target).dependent)
                return DeferredEvidence { };
            return MissingEvidence { };
        }
        if (!active.emplace(interface, target).second)
            return std::move(matches.front());
        const auto &match = matches.front();
        const auto &entry = entries[match.instance];
        GenericBindings bindings;
        for (std::size_t i = 0; i < entry.parameters.size(); ++i)
            bindings.bind(entry.parameters[i].symbol, match.arguments[i]);
        TypeSubstitution substitution(types, std::move(bindings));
        bool pending = false;
        if (context) {
            for (auto prerequisite : context->prerequisites(predicate)) {
                const auto evidence = self(prerequisite, self);
                if (std::holds_alternative<MissingEvidence>(evidence))
                    return MissingEvidence { };
                pending |= std::holds_alternative<DeferredEvidence>(evidence);
            }
        }
        for (auto bound : entry.constraints.interfaces()) {
            const auto evidence = self(
                Implements(substitution.apply(bound.subject), substitution.apply(bound.interface)),
                self);
            if (std::holds_alternative<MissingEvidence>(evidence))
                return MissingEvidence { };
            pending |= std::holds_alternative<DeferredEvidence>(evidence);
        }
        active.erase({ interface, target });
        if (pending)
            return DeferredEvidence { };
        return std::move(matches.front());
    };
    return satisfies(predicate, satisfies);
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
        // Only the graphs reachable from this candidate and query enter the probe.
        HIRTypeTable local;
        TypeImport input(types, local);
        TypeSolver solver(local);
        solver.origins.push_back({ entry.span });
        auto bindings = variables(solver, entry.parameters);
        TypeSubstitution substitution(local, bindings);
        if (interface_type)
            solver.equate(substitution.apply(input.apply(entry.interface_type)),
                input.apply(*interface_type), 0);
        solver.equate(
            substitution.apply(input.apply(entry.target_type)), input.apply(target_type), 0);
        const auto solution = solver.unify();
        if (!solution.errors.empty() || !solution.constraints.entries().empty()
            || !solution.constants.conflicts.empty() || !solution.constants.unresolved.empty())
            continue;
        InstanceMatch match { index, { } };
        TypeAnalysis analysis(local);
        for (const auto &parameter : entry.parameters) {
            if (parameter.kind == GenericParameter::Kind::Type) {
                const auto type = solution.resolve(bindings.types.at(parameter.symbol));
                if (analysis.inspect(type).inference)
                    break;
                match.arguments.emplace_back(type);
            } else {
                const auto value = solution.resolve(bindings.constants.at(parameter.symbol));
                if (analysis.inspect(value).inference)
                    break;
                match.arguments.emplace_back(value);
            }
        }
        if (match.arguments.size() != entry.parameters.size())
            continue;
        auto output = input.reverse(types);
        for (auto &argument : match.arguments)
            argument = argument.is_type() ? GenericArgument(output.apply(argument.type_id()))
                                          : GenericArgument(output.constant(argument.constant()));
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
    HIRTypeTable local;
    TypeImport input(types, local);
    TypeSolver solver(local);
    solver.origins.push_back({ entries[left].span, entries[right].span });
    TypeSubstitution a(local, variables(solver, entries[left].parameters));
    TypeSubstitution b(local, variables(solver, entries[right].parameters));
    solver.equate(a.apply(input.apply(entries[left].interface_type)),
        b.apply(input.apply(entries[right].interface_type)), 0);
    solver.equate(a.apply(input.apply(entries[left].target_type)),
        b.apply(input.apply(entries[right].target_type)), 0);
    const auto solution = solver.unify();
    return solution.errors.empty() && solution.constants.conflicts.empty();
}
} // namespace ryo::compiler
