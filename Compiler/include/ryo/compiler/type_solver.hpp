#pragma once

#include <cstddef>
#include <optional>
#include <unordered_set>
#include <utility>
#include <vector>

#include <ryo/compiler/big_int.hpp>
#include <ryo/compiler/constant_expression.hpp>
#include <ryo/compiler/constant_solver.hpp>

namespace ryo::compiler {

struct GenericTerm;
struct TypeTerm {
    enum class Kind {
        Variable,
        Parameter,
        Symbol,
        Pointer,
        Slice,
        Array,
        Common,
        Unit,
        Never
    } kind = Kind::Variable;
    std::size_t variable = 0;
    std::size_t symbol = 0;
    std::vector<GenericTerm> arguments;
    std::optional<ConstantExpression> array_length;
    bool operator==(const TypeTerm &) const;
    [[nodiscard]] bool dependent() const;
    TypeTerm();
    ~TypeTerm();
    TypeTerm(const TypeTerm &);
    TypeTerm(TypeTerm &&) noexcept;
    TypeTerm &operator=(const TypeTerm &);
    TypeTerm &operator=(TypeTerm &&) noexcept;
    TypeTerm(
        Kind kind, std::size_t variable, std::size_t symbol, std::vector<GenericTerm> arguments);
};

struct GenericTerm {
    std::variant<TypeTerm, ConstantExpression> value;
    bool operator==(const GenericTerm &) const = default;
    GenericTerm(TypeTerm type)
        : value(std::move(type))
    {
    }
    GenericTerm(ConstantExpression constant)
        : value(std::move(constant))
    {
    }
};

inline bool TypeTerm::operator==(const TypeTerm &) const = default;
inline TypeTerm::TypeTerm() = default;
inline TypeTerm::~TypeTerm() = default;
inline TypeTerm::TypeTerm(const TypeTerm &) = default;
inline TypeTerm::TypeTerm(TypeTerm &&) noexcept = default;
inline TypeTerm &TypeTerm::operator=(const TypeTerm &) = default;
inline TypeTerm &TypeTerm::operator=(TypeTerm &&) noexcept = default;
inline TypeTerm::TypeTerm(
    Kind kind, std::size_t variable, std::size_t symbol, std::vector<GenericTerm> arguments)
    : kind(kind)
    , variable(variable)
    , symbol(symbol)
    , arguments(std::move(arguments))
{
}

struct TypeConstraintError {
    std::size_t origin = 0;
    enum class Kind {
        Conflict,
        NoCommonType,
        NonInteger,
        NonPointer,
        NonEqualityComparable,
        UndeterminedPointer,
        UndeterminedEqualityComparable,
    } kind = Kind::Conflict;
    std::optional<TypeTerm> subject = std::nullopt;
};

struct TypeConstraint {
    enum class Kind { Equal, Convertible, Integer, Pointer, EqualityComparable } kind = Kind::Equal;
    TypeTerm left;
    TypeTerm right;
    std::size_t origin = 0;
};

struct TypeSolution {
    std::vector<std::optional<TypeTerm>> bindings;
    std::vector<TypeConstraintError> errors;
    std::vector<TypeConstraint> constraints;
    ConstantSolver constants;
    std::unordered_map<std::size_t, ConstantIntegerType> integer_types;

    [[nodiscard]] TypeTerm resolve(const TypeTerm &term) const;
    [[nodiscard]] std::optional<TypeTerm> common_type_failure(const TypeTerm &term) const;
};

class TypeSolver {
public:
    [[nodiscard]] TypeTerm variable();
    [[nodiscard]] static TypeTerm parameter(std::size_t identity);
    [[nodiscard]] static TypeTerm symbol(
        std::size_t identity, std::vector<GenericTerm> arguments = { });
    [[nodiscard]] static TypeTerm pointer(TypeTerm pointee);
    [[nodiscard]] static TypeTerm slice(TypeTerm element);
    [[nodiscard]] static TypeTerm array(TypeTerm element, ConstantExpression length);
    [[nodiscard]] static TypeTerm common(TypeTerm left, TypeTerm right);
    [[nodiscard]] static TypeTerm unit();
    [[nodiscard]] static TypeTerm never();

    void equate(TypeTerm left, TypeTerm right, std::size_t origin);
    void coerce(TypeTerm source, TypeTerm target, std::size_t origin);
    void require_integer(TypeTerm term, std::size_t origin);
    void require_pointer(TypeTerm term, std::size_t origin);
    void require_equality_comparable(TypeTerm term, std::size_t origin);

    [[nodiscard]] TypeSolution unify() const;
    ConstantSolver constants;
    std::unordered_map<std::size_t, ConstantIntegerType> integer_types;
    std::unordered_set<std::size_t> argument_variables;
    [[nodiscard]] TypeSolution solve_constraints(TypeSolution solution,
        const std::unordered_set<std::size_t> &integer_symbols, std::size_t default_integer_symbol,
        bool finalize = true) const;

private:
    struct Equation {
        TypeTerm left;
        TypeTerm right;
        std::size_t origin = 0;
        bool coercion = false;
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
