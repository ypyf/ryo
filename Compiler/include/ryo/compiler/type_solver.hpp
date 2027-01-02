#pragma once

#include <ryo/compiler/constant_solver.hpp>
#include <ryo/compiler/type_constraints.hpp>
#include <unordered_set>

namespace ryo::compiler {

struct TypeConstraintError {
    std::vector<SourceSpan> origins;
    enum class Kind {
        Conflict,
        NotConvertible,
        ConstantConflict,
        NoCommonType,
        NonInteger,
        NonNumeric,
        NonFloating,
        NonPointer,
        Incomplete,
        NonNilCompatible,
        NonEqualityComparable,
        UndeterminedPointer,
        UndeterminedNilCompatible,
    } kind = Kind::Conflict;
    std::optional<TypeId> subject = std::nullopt;
    std::optional<TypeId> other = std::nullopt;
};

class TypeSolution {
public:
    explicit TypeSolution(HIRTypeTable &types)
        : types_(&types)
    {
    }
    std::vector<TypeConstraintError> errors;
    ConstraintSet constraints;
    ConstantSolver constants;

    [[nodiscard]] TypeId resolve(TypeId id) const;
    [[nodiscard]] ConstantExpression resolve(const ConstantExpression &expression) const;
    void bind(TypeId variable, TypeId type);
    void solve_constants();

private:
    HIRTypeTable *types_;
    std::unordered_map<TypeId, TypeId> bindings_;
    mutable std::unordered_map<TypeId, TypeId> resolved_;
};

class TypeSolver {
public:
    explicit TypeSolver(HIRTypeTable &types, const InterfaceInstances *instances = nullptr)
        : types_(types)
        , instances_(instances)
    {
    }
    [[nodiscard]] TypeId variable();
    void equate(TypeId left, TypeId right, std::size_t origin);
    void coerce(TypeId source, TypeId target, std::size_t origin);
    void additive(TypeId result, TypeId left, TypeId right, std::size_t origin);
    void require_type(const ConstraintPayload &payload, std::size_t origin);
    void require_numeric(TypeId term, std::size_t origin, bool floating = false);
    std::optional<TypeId> default_float;
    void require_integer(TypeId term, std::size_t origin);
    void require_pointer(TypeId term, std::size_t origin);
    void require_nil_compatible(TypeId term, std::size_t origin);
    void require_equality_comparable(TypeId left, TypeId right, std::size_t origin);
    enum class Unification { Exact, InstanceOverlap };
    [[nodiscard]] TypeSolution unify(Unification mode = Unification::Exact) const;
    [[nodiscard]] TypeSolution solve_constraints(
        TypeSolution solution, TypeId default_integer, bool finalize = true) const;

    ConstantSolver constants;
    std::unordered_set<TypeId> argument_variables;
    // Contextual constant conversions retain their default type as inference evidence.
    std::unordered_map<TypeId, TypeId> conversion_sources;
    std::vector<std::vector<SourceSpan>> origins;

private:
    struct Equation {
        TypeId left { };
        TypeId right { };
        std::size_t origin = 0;
        enum class Kind { Equal, Coerce, Additive } kind = Kind::Equal;
        TypeId result { };
    };
    HIRTypeTable &types_;
    const InterfaceInstances *instances_;
    std::vector<Equation> equations_;
    std::vector<std::pair<UnaryTypeConstraint, std::size_t>> requirements_;
    std::vector<Equation> comparisons_;
};

} // namespace ryo::compiler
