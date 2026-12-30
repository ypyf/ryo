#pragma once

#include <map>
#include <ryo/compiler/hir.hpp>

namespace ryo::compiler {

using FunctionId = std::uint32_t;

struct InterfaceInstance {
    bool tuple_equality = false;
    TypeId interface_type = 0;
    TypeId target_type = 0;
    std::vector<GenericParameter> parameters;
    ConstraintSet constraints = { };
    // Positions correspond to the interface's directly declared methods.
    std::vector<FunctionId> methods;
    // Generated calls such as tuple equality can only use checked concrete targets.
    struct Specialization {
        std::vector<GenericArgument> arguments;
        FunctionId function;
    };
    std::map<std::size_t, std::vector<Specialization>> specialized_methods;
    // Variadic implementations are checked separately for each called arity.
    std::vector<std::optional<std::map<std::size_t, FunctionId>>> variadic_methods;
    std::size_t file_index = 0;
    SourceSpan span;
};

struct InterfaceMethodCall {
    Implements owner;
    std::size_t method;
};

// Equality uses the two signature operands, and may become intrinsic after substitution.
struct EqualityCall { };
struct HIRInterfaceCall {
    std::variant<InterfaceMethodCall, EqualityCall> dispatch;
    [[nodiscard]] bool valid_dispatch(const HIRTypeTable &types) const;
    void map_signature(const auto &type)
    {
        if (auto *method = std::get_if<InterfaceMethodCall>(&dispatch)) {
            method->owner.subject = type(method->owner.subject);
            method->owner.interface = type(method->owner.interface);
        }
        return_type = type(return_type);
        for (auto &parameter : parameter_types)
            parameter = type(parameter);
        for (auto &effect : uses_bounds)
            effect = type(effect);
        for (auto &parameter : generic_parameters)
            if (parameter.constant_type)
                parameter.constant_type = type(*parameter.constant_type);
    }
    std::vector<TypeId> parameter_types = { };
    TypeId return_type = 0;
    std::vector<TypeId> uses_bounds = { };
    std::vector<GenericParameter> generic_parameters = { };
    ConstraintSet constraints = { };
    std::vector<GenericArgument> generic_arguments = { };
    std::optional<std::size_t> variadic_arity = std::nullopt;
};

struct InstanceMatch {
    std::size_t instance = 0;
    std::vector<GenericArgument> arguments;
};

struct InterfaceContext {
    std::function<bool(Implements)> assumed;
    std::function<std::vector<Implements>(Implements)> prerequisites;
};
struct AssumedEvidence { };
struct IntrinsicEquality {
    TypeId common;
};
struct DeferredEvidence { };
struct MissingEvidence {
    std::optional<TypeId> failed_common = std::nullopt;
};
using InterfaceEvidence = std::variant<InstanceMatch, AssumedEvidence, IntrinsicEquality,
    DeferredEvidence, MissingEvidence>;

// Canonical instance patterns are shared by checking and concrete preparation.
class InterfaceInstances {
public:
    std::vector<InterfaceInstance> entries;
    [[nodiscard]] InterfaceEvidence resolve(
        HIRTypeTable &types, Implements predicate, const InterfaceContext *context = nullptr) const;
    [[nodiscard]] InterfaceEvidence resolve_equality(
        HIRTypeTable &types, TypeId left, TypeId right) const;
    std::optional<TypeId> equality_interface;
    [[nodiscard]] std::optional<TypeId> equality_bound(HIRTypeTable &types, TypeId right) const;
    [[nodiscard]] std::vector<InstanceMatch> find(
        HIRTypeTable &types, std::optional<TypeId> interface_type, TypeId target_type) const;
    [[nodiscard]] bool overlaps(HIRTypeTable &types, std::size_t left, std::size_t right) const;
};

} // namespace ryo::compiler
