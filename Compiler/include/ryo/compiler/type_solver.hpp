#pragma once

#include <cstddef>
#include <optional>
#include <unordered_set>
#include <vector>

namespace ryo::compiler {

struct TypeTerm {
    enum class Kind { Variable, Parameter, Symbol, Pointer, Slice, Unit, Never } kind = Kind::Variable;
    std::size_t variable = 0;
    std::size_t symbol = 0;
    std::vector<TypeTerm> arguments;
};

struct TypeConstraintError {
    std::size_t origin = 0;
    enum class Kind {
        Conflict,
        NonInteger,
        NonPointer,
        NonEqualityComparable,
        UndeterminedPointer,
        UndeterminedEqualityComparable,
    } kind = Kind::Conflict;
};

struct TypeConstraint {
    enum class Kind { Equal, Integer, Pointer, EqualityComparable } kind = Kind::Equal;
    TypeTerm left;
    TypeTerm right;
    std::size_t origin = 0;
};

struct TypeSolution {
    std::vector<std::optional<TypeTerm>> bindings;
    std::vector<TypeConstraintError> errors;
    std::vector<TypeConstraint> constraints;

    [[nodiscard]] TypeTerm resolve(const TypeTerm &term) const;
};

class TypeSolver {
public:
    [[nodiscard]] TypeTerm variable();
    [[nodiscard]] static TypeTerm parameter(std::size_t identity);
    [[nodiscard]] static TypeTerm symbol(
        std::size_t identity, std::vector<TypeTerm> arguments = { });
    [[nodiscard]] static TypeTerm pointer(TypeTerm pointee);
    [[nodiscard]] static TypeTerm slice(TypeTerm element);
    [[nodiscard]] static TypeTerm unit();
    [[nodiscard]] static TypeTerm never();

    void equate(TypeTerm left, TypeTerm right, std::size_t origin);
    void require_integer(TypeTerm term, std::size_t origin);
    void require_pointer(TypeTerm term, std::size_t origin);
    void require_equality_comparable(TypeTerm term, std::size_t origin);

    [[nodiscard]] TypeSolution unify() const;
    [[nodiscard]] TypeSolution solve_constraints(TypeSolution solution,
        const std::unordered_set<std::size_t> &integer_symbols,
        std::size_t default_integer_symbol, bool finalize = true) const;

private:
    struct Equation {
        TypeTerm left;
        TypeTerm right;
        std::size_t origin = 0;
    };
    struct Requirement {
        TypeTerm term;
        std::size_t origin = 0;
        enum class Kind { Integer, Pointer, EqualityComparable } kind = Kind::Integer;
    };

    std::size_t variable_count_ = 0;
    std::vector<Equation> equations_;
    std::vector<Requirement> requirements_;
};

} // namespace ryo::compiler
