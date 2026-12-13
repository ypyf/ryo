#pragma once

#include <map>
#include <span>
#include <tuple>

#include <ryo/compiler/hir_types.hpp>

namespace ryo::compiler {

class InterfaceInstances;

struct HIRTypeConstraint {
    enum class Kind {
        Equal,
        Convertible,
        Numeric,
        Floating,
        Integer,
        Pointer,
        NilCompatible,
        EqualityComparable
    } kind = Kind::Equal;
    TypeId left = 0;
    std::optional<TypeId> right;
    std::vector<SourceSpan> origins;
    [[nodiscard]] std::optional<bool> satisfied(
        HIRTypeTable &types, const InterfaceInstances *instances = nullptr) const;
};

// Semantic identity and diagnostic provenance are independent. A requirement
// is solved once per substitution while retaining every source that requires it.
class TypeConstraints {
public:
    void add(HIRTypeConstraint::Kind kind, TypeId left, std::optional<TypeId> right,
        std::span<const SourceSpan> origins, HIRTypeTable &types);
    void substitute(HIRTypeTable &types, TypeSubstitution &substitution);
    [[nodiscard]] const std::vector<HIRTypeConstraint> &entries() const { return entries_; }
    [[nodiscard]] std::size_t revision() const { return revision_; }

private:
    using Key = std::tuple<HIRTypeConstraint::Kind, TypeId, std::optional<TypeId>>;
    std::map<Key, std::size_t> index_;
    std::vector<HIRTypeConstraint> entries_;
    std::size_t revision_ = 0;
};

struct HIRConstantConstraint {
    enum class Kind { Equal, NotEqual, Representable, Boolean, Defined } kind = Kind::Defined;
    ConstantExpression left;
    std::optional<ConstantExpression> right;
    std::optional<TypeId> type;
    std::vector<SourceSpan> origins;
    [[nodiscard]] std::optional<bool> satisfied(const HIRTypeTable &types) const;
};

class ConstantConstraints {
public:
    void add(HIRConstantConstraint constraint);
    void substitute(TypeSubstitution &substitution);
    [[nodiscard]] const std::vector<HIRConstantConstraint> &entries() const { return entries_; }
    [[nodiscard]] std::size_t revision() const { return revision_; }

private:
    using Key = std::tuple<HIRConstantConstraint::Kind, std::string, std::optional<std::string>,
        std::optional<TypeId>>;
    std::map<Key, std::size_t> index_;
    std::vector<HIRConstantConstraint> entries_;
    std::size_t revision_ = 0;
};

} // namespace ryo::compiler
