#pragma once

#include <map>
#include <ranges>
#include <ryo/compiler/generic.hpp>

namespace ryo::compiler {
class HIRTypeTable;
class TypeSubstitution;
class InterfaceInstances;

struct Implements {
    TypeId subject, interface;
    Implements(TypeId subject, TypeId interface)
        : subject(subject)
        , interface(interface)
    {
    }
};
struct UnaryTypeConstraint {
    enum class Kind { Numeric, Floating, Integer, Pointer, NilCompatible } kind;
    TypeId subject;
    UnaryTypeConstraint(Kind kind, TypeId subject)
        : kind(kind)
        , subject(subject)
    {
    }
};
struct BinaryTypeConstraint {
    enum class Kind { Equal, Convertible, EqualityComparable } kind;
    TypeId left, right;
    BinaryTypeConstraint(Kind kind, TypeId left, TypeId right)
        : kind(kind)
        , left(left)
        , right(right)
    {
    }
};
struct UnaryConstantConstraint {
    enum class Kind { Boolean, Defined } kind;
    ConstantExpression value;
    UnaryConstantConstraint(Kind kind, ConstantExpression value)
        : kind(kind)
        , value(std::move(value))
    {
    }
};
struct BinaryConstantConstraint {
    enum class Kind { Equal, NotEqual } kind;
    ConstantExpression left, right;
    BinaryConstantConstraint(Kind kind, ConstantExpression left, ConstantExpression right)
        : kind(kind)
        , left(std::move(left))
        , right(std::move(right))
    {
    }
};
struct Representable {
    ConstantExpression value;
    TypeId type;
    Representable(ConstantExpression value, TypeId type)
        : value(std::move(value))
        , type(type)
    {
    }
};
using ConstraintPayload = std::variant<Implements, UnaryTypeConstraint, BinaryTypeConstraint,
    UnaryConstantConstraint, BinaryConstantConstraint, Representable>;
struct Constraint {
    ConstraintPayload payload;
    std::vector<SourceSpan> origins;
    [[nodiscard]] bool is(auto kind) const
    {
        return std::visit(
            [&](const auto &p) {
                if constexpr (requires { p.kind == kind; })
                    return p.kind == kind;
                else
                    return false;
            },
            payload);
    }
    [[nodiscard]] TypeId left_type() const
    {
        if (auto b = std::get_if<BinaryTypeConstraint>(&payload))
            return b->left;
        return std::get<UnaryTypeConstraint>(payload).subject;
    }
    [[nodiscard]] std::optional<TypeId> right_type() const
    {
        if (auto b = std::get_if<BinaryTypeConstraint>(&payload))
            return b->right;
        return std::nullopt;
    }
    void transform(const auto &type, const auto &constant)
    {
        std::visit(
            [&](auto &p) {
                using T = std::decay_t<decltype(p)>;
                if constexpr (std::is_same_v<T, Implements>) {
                    p.subject = type(p.subject);
                    p.interface = type(p.interface);
                } else if constexpr (std::is_same_v<T, UnaryTypeConstraint>)
                    p.subject = type(p.subject);
                else if constexpr (std::is_same_v<T, BinaryTypeConstraint>) {
                    p.left = type(p.left);
                    p.right = type(p.right);
                } else if constexpr (std::is_same_v<T, BinaryConstantConstraint>) {
                    p.left = constant(p.left);
                    p.right = constant(p.right);
                } else {
                    p.value = constant(p.value);
                    if constexpr (std::is_same_v<T, Representable>)
                        p.type = type(p.type);
                }
            },
            payload);
    }
};

class ConstraintSet {
public:
    void add(ConstraintPayload payload, const std::vector<SourceSpan> &origins,
        const HIRTypeTable &types);
    void substitute(HIRTypeTable &types, TypeSubstitution &substitution);
    void transform(const HIRTypeTable &types, const auto &type, const auto &constant)
    {
        ConstraintSet result;
        for (auto &p : entries_) {
            p.transform(type, constant);
            result.add(std::move(p.payload), p.origins, types);
        }
        *this = std::move(result);
    }
    [[nodiscard]] const std::vector<Constraint> &entries() const { return entries_; }
    [[nodiscard]] auto interfaces() const
    {
        return entries_ | std::views::filter([](const Constraint &p) {
            return std::holds_alternative<Implements>(p.payload);
        }) | std::views::transform([](const Constraint &p) {
            return std::get<Implements>(p.payload);
        });
    }
    [[nodiscard]] std::size_t revision() const { return revision_; }

private:
    std::size_t revision_ = 0;
    using Key = std::tuple<std::size_t, int, TypeId, TypeId, std::string, std::string>;
    std::map<Key, std::size_t> index_;
    std::vector<Constraint> entries_;
};
}
