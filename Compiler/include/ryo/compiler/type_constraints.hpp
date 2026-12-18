#pragma once
#include <ryo/compiler/hir_types.hpp>

namespace ryo::compiler {
struct InterfaceContext;
enum class ConstraintFailure {
    TypeMismatch,
    NotConvertible,
    NotComparable,
    MissingInstance,
    InvalidConstant,
    NotRepresentable,
    NoCommonType
};
struct Satisfied { };
struct Deferred {
    std::vector<TypeId> types;
    std::vector<ConstantExpression> constants;
    bool inference = false;
    bool rigid = false;
    bool pending_common = false;
};
struct Unsatisfied {
    ConstraintFailure reason;
    std::optional<TypeId> failed_common = std::nullopt;
};
struct ConstraintResult {
    std::variant<Satisfied, Deferred, Unsatisfied> state;
    [[nodiscard]] bool satisfied() const { return std::holds_alternative<Satisfied>(state); }
    [[nodiscard]] const Deferred *deferred() const { return std::get_if<Deferred>(&state); }
    [[nodiscard]] const Unsatisfied *failure() const { return std::get_if<Unsatisfied>(&state); }
};

class ConstraintEvaluator {
public:
    explicit ConstraintEvaluator(HIRTypeTable &types, const InterfaceInstances *instances = nullptr,
        const InterfaceContext *context = nullptr)
        : types_(types)
        , instances_(instances)
        , context_(context)
        , analysis_(types)
    {
    }
    [[nodiscard]] ConstraintResult evaluate(const Constraint &constraint);
    static ConstraintResult evaluate_constant(
        const HIRTypeTable &types, const Constraint &constraint);

private:
    HIRTypeTable &types_;
    const InterfaceInstances *instances_;
    const InterfaceContext *context_;
    TypeAnalysis analysis_;
};
inline auto type_queries(const ConstraintSet &set)
{
    return set.entries() | std::views::filter([](const Constraint &p) {
        return std::holds_alternative<UnaryTypeConstraint>(p.payload)
            || std::holds_alternative<BinaryTypeConstraint>(p.payload);
    });
}
inline auto constant_queries(const ConstraintSet &set)
{
    return set.entries() | std::views::filter([](const Constraint &p) {
        return std::holds_alternative<UnaryConstantConstraint>(p.payload)
            || std::holds_alternative<BinaryConstantConstraint>(p.payload)
            || std::holds_alternative<Representable>(p.payload);
    });
}
}
