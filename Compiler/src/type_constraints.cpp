#include <ryo/compiler/type_constraints.hpp>

#include <algorithm>
#include <unordered_set>

namespace ryo::compiler {

std::optional<bool> HIRTypeConstraint::satisfied(const HIRTypeTable &types) const
{
    const auto open = [&](TypeId id) {
        const auto &type = types.records[types.resolve_alias(id)];
        return type.parameter || type.kind == HIRType::Kind::Inference
            || type.kind == HIRType::Kind::Common;
    };
    const auto equal = [&](TypeId x, TypeId y, const auto &self) -> std::optional<bool> {
        x = types.resolve_alias(x);
        y = types.resolve_alias(y);
        const auto &a = types.records[x];
        const auto &b = types.records[y];
        if (x == y || a.kind == HIRType::Kind::Never || b.kind == HIRType::Kind::Never)
            return true;
        if (open(x) || open(y))
            return std::nullopt;
        if (a.kind != b.kind || a.read_only != b.read_only || a.symbol != b.symbol
            || a.parameter != b.parameter || a.effect_declaration != b.effect_declaration
            || a.arguments.size() != b.arguments.size()
            || (!a.symbol && !a.effect_declaration && a.name != b.name))
            return false;
        bool pending = false;
        const auto constant = [&](const ConstantExpression &a, const ConstantExpression &b) {
            if (a == b)
                return true;
            if (a.dependent() || b.dependent()) {
                pending = true;
                return true;
            }
            return false;
        };
        if (a.array_length && b.array_length && !constant(*a.array_length, *b.array_length))
            return false;
        for (std::size_t i = 0; i < a.arguments.size(); ++i) {
            const auto &aarg = a.arguments[i];
            const auto &barg = b.arguments[i];
            if (aarg.is_type() != barg.is_type())
                return false;
            if (aarg.is_type()) {
                const auto result = self(aarg.type_id(), barg.type_id(), self);
                if (result == false)
                    return false;
                pending |= !result.has_value();
            } else if (!constant(aarg.constant(), barg.constant()))
                return false;
        }
        return pending ? std::nullopt : std::optional { true };
    };
    const auto id = types.resolve_alias(left);
    const auto &type = types.records[id];
    if (type.kind == HIRType::Kind::Never)
        return true;
    switch (kind) {
    case Kind::Equal:
        return equal(left, *right, equal);
    case Kind::Convertible: {
        if (types.implicitly_convertible(left, *right))
            return true;
        if (open(left) || open(*right))
            return std::nullopt;
        const auto &target = types.records[types.resolve_alias(*right)];
        if (target.kind == HIRType::Kind::Never)
            return false;
        if (type.kind == target.kind
            && (type.kind == HIRType::Kind::Pointer || type.kind == HIRType::Kind::Slice)
            && (!type.read_only || target.read_only))
            return equal(
                type.arguments.front().type_id(), target.arguments.front().type_id(), equal);
        if (type.kind == HIRType::Kind::Pointer && target.kind == HIRType::Kind::Slice
            && (!type.read_only || target.read_only)) {
            const auto &pointee
                = types.records[types.resolve_alias(type.arguments.front().type_id())];
            if (pointee.kind == HIRType::Kind::Array)
                return equal(
                    pointee.arguments.front().type_id(), target.arguments.front().type_id(), equal);
        }
        return equal(left, *right, equal);
    }
    case Kind::Numeric:
        return open(id) ? std::nullopt : std::optional { types.integer_type(id).has_value() || types.float_type(id).has_value() };
    case Kind::Floating:
        return open(id) ? std::nullopt : std::optional { types.float_type(id).has_value() };
    case Kind::Integer:
        return open(id) ? std::nullopt : std::optional { types.integer_type(id).has_value() };
    case Kind::Pointer:
        return open(id) ? std::nullopt : std::optional { type.kind == HIRType::Kind::Pointer };
    case Kind::EqualityComparable: {
        std::unordered_set<TypeId> active;
        const auto comparable = [&](TypeId id, const auto &self) -> std::optional<bool> {
            id = types.resolve_alias(id);
            if (open(id))
                return std::nullopt;
            const auto &type = types.records[id];
            if (type.kind == HIRType::Kind::Slice)
                return false;
            if (type.kind == HIRType::Kind::Pointer || type.kind == HIRType::Kind::Unit
                || type.kind == HIRType::Kind::Never)
                return true;
            if (!active.insert(id).second)
                return false; // A by-value cycle has no finite representation.
            bool pending = false;
            const auto member = [&](TypeId child) {
                const auto result = self(child, self);
                pending |= !result.has_value();
                return result != false;
            };
            bool valid = true;
            if (type.kind == HIRType::Kind::Array)
                valid = member(type.arguments.front().type_id());
            else if (type.underlying)
                valid = member(*type.underlying);
            else {
                for (const auto &field : type.fields)
                    valid &= member(field.type);
                for (const auto &variant : type.variants)
                    if (variant.payload)
                        valid &= member(*variant.payload);
            }
            active.erase(id);
            return !valid ? std::optional { false }
                : pending ? std::nullopt
                          : std::optional { true };
        };
        return comparable(id, comparable);
    }
    }
    return false;
}

void TypeConstraints::add(HIRTypeConstraint::Kind kind, TypeId left, std::optional<TypeId> right,
    std::span<const SourceSpan> origins, HIRTypeTable &types)
{
    left = types.resolve_alias(left);
    if (right)
        right = types.resolve_alias(*right);
    if (kind == HIRTypeConstraint::Kind::Equal && right && left > *right)
        std::swap(left, *right);
    const auto [entry, inserted] = index_.try_emplace(Key { kind, left, right }, entries_.size());
    if (inserted) {
        entries_.push_back({ kind, left, right, { } });
        ++revision_;
    }
    auto &existing = entries_[entry->second].origins;
    for (const auto &origin : origins)
        if (std::ranges::none_of(existing, [&](const SourceSpan &candidate) {
                return candidate.file_index == origin.file_index
                    && candidate.begin_offset == origin.begin_offset
                    && candidate.end_offset == origin.end_offset;
            })) {
            existing.push_back(origin);
            ++revision_;
        }
}

void TypeConstraints::substitute(HIRTypeTable &types, TypeSubstitution &substitution)
{
    TypeConstraints result;
    for (const auto &constraint : entries_)
        result.add(constraint.kind, substitution.apply(constraint.left),
            constraint.right ? std::optional { substitution.apply(*constraint.right) }
                             : std::nullopt,
            constraint.origins, types);
    *this = std::move(result);
}

std::optional<bool> HIRConstantConstraint::satisfied(const HIRTypeTable &types) const
{
    if (left.dependent() || (right && right->dependent()))
        return std::nullopt;
    const auto value = evaluate(left);
    if (!value)
        return false;
    if (kind == Kind::Defined)
        return true;
    if (kind == Kind::Boolean)
        return std::holds_alternative<bool>(*value);
    if (kind == Kind::Equal)
        return right && value == evaluate(*right);
    const auto *integer = std::get_if<BigInt>(&*value);
    if (!type || *type >= types.records.size())
        return false;
    const auto &target = types.records[types.resolve_alias(*type)];
    if (target.parameter || target.kind == HIRType::Kind::Inference
        || target.kind == HIRType::Kind::Common)
        return std::nullopt;
    if (const auto bits = types.float_type(*type)) {
        if (integer)
            return BigFloat::integer_is_exactly_representable(*integer, *bits);
        if (const auto *f = std::get_if<BigFloat>(&*value)) return !f->rounded(*bits).infinite();
        return false;
    }
    if (!integer) return false;
    const auto &layout = types.records[types.resolve_alias(*type)].layout;
    if (!layout || !layout->scalar_signed)
        return false;
    const auto bits = layout->pointer_sized ? 64U : layout->scalar_bits.value_or(0);
    return *layout->scalar_signed ? integer->fits_signed(bits) : integer->fits_unsigned(bits);
}

void ConstantConstraints::add(HIRConstantConstraint constraint)
{
    auto left = constraint.left.identity();
    auto right = constraint.right ? std::optional { constraint.right->identity() } : std::nullopt;
    if (constraint.kind == HIRConstantConstraint::Kind::Equal && right && left > *right) {
        std::swap(left, *right);
        std::swap(constraint.left, *constraint.right);
    }
    const auto [entry, inserted] = index_.try_emplace(
        Key { constraint.kind, left, right, constraint.type }, entries_.size());
    if (inserted) {
        entries_.push_back(
            { constraint.kind, constraint.left, constraint.right, constraint.type, { } });
        ++revision_;
    }
    auto &origins = entries_[entry->second].origins;
    for (const auto &origin : constraint.origins)
        if (std::ranges::none_of(origins, [&](const SourceSpan &existing) {
                return existing.file_index == origin.file_index
                    && existing.begin_offset == origin.begin_offset
                    && existing.end_offset == origin.end_offset;
            })) {
            origins.push_back(origin);
            ++revision_;
        }
}

void ConstantConstraints::substitute(TypeSubstitution &substitution)
{
    ConstantConstraints result;
    for (auto constraint : entries_) {
        constraint.left = substitution.constant(constraint.left);
        if (constraint.right)
            constraint.right = substitution.constant(*constraint.right);
        if (constraint.type)
            constraint.type = substitution.apply(*constraint.type);
        result.add(std::move(constraint));
    }
    *this = std::move(result);
}

} // namespace ryo::compiler
