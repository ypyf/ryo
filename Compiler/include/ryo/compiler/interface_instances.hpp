#pragma once

#include <ryo/compiler/hir_types.hpp>

namespace ryo::compiler {

using FunctionId = std::uint32_t;

enum class EqualityKind { Intrinsic, Instance, Deferred, Invalid };
[[nodiscard]] EqualityKind equality_kind(HIRTypeTable &types, TypeId left, TypeId right);

struct InterfaceInstance {
    bool tuple_equality = false;
    TypeId interface_type = 0;
    TypeId target_type = 0;
    std::vector<GenericParameter> parameters;
    // Positions correspond to the interface's directly declared methods.
    std::vector<FunctionId> methods;
    // Variadic implementations are checked separately for each called arity.
    std::vector<std::optional<std::map<std::size_t, FunctionId>>> variadic_methods;
    std::size_t file_index = 0;
    SourceSpan span;
};

struct InterfaceRequirement {
    // Equality permits intrinsic scalar/pointer/unit evidence after substitution.
    // Ordinary interface calls always require an explicit instance.
    bool equality = false;
    std::optional<TypeId> interface_type;
    TypeId target_type = 0;
    std::size_t method = 0;
    std::vector<TypeId> parameter_types;
    TypeId return_type = 0;
    std::vector<TypeId> uses_bounds;
    std::vector<GenericParameter> generic_parameters;
    std::vector<GenericArgument> generic_arguments;
    std::optional<std::size_t> variadic_arity = std::nullopt;
};

struct InstanceMatch {
    std::size_t instance = 0;
    std::vector<GenericArgument> arguments;
};

// Canonical instance patterns are shared by checking and concrete preparation.
class InterfaceInstances {
public:
    std::vector<InterfaceInstance> entries;
    std::optional<TypeId> equality_interface;
    [[nodiscard]] std::optional<bool> equality_comparable(
        HIRTypeTable &types, TypeId left, TypeId right) const;
    [[nodiscard]] std::optional<TypeId> equality_bound(HIRTypeTable &types, TypeId right) const;
    [[nodiscard]] std::vector<InstanceMatch> find(
        HIRTypeTable &types, std::optional<TypeId> interface_type, TypeId target_type) const;
    [[nodiscard]] bool overlaps(HIRTypeTable &types, std::size_t left, std::size_t right) const;
};

} // namespace ryo::compiler
