#include <ryo/compiler/interface_instances.hpp>
#include <ryo/compiler/type_constraints.hpp>

#include <algorithm>

namespace ryo::compiler {

namespace {

void collect(Deferred &pending, const TypeProperties &info)
{
    pending.inference |= info.inference;
    pending.rigid |= info.rigid;
    pending.pending_common |= info.pending_common;
}

bool open_type(const HIRType &type)
{
    return type.parameter || type.kind == HIRType::Kind::Inference
        || type.kind == HIRType::Kind::Common;
}

ConstraintResult check_binary(const BinaryTypeConstraint &constraint, HIRTypeTable &types)
{
    const auto [kind, left, right] = constraint;
    const auto reason = kind == BinaryTypeConstraint::Kind::Convertible
        ? ConstraintFailure::NotConvertible
        : ConstraintFailure::TypeMismatch;
    const auto equal = [&](TypeId x, TypeId y, const auto &self) -> ConstraintResult {
        x = types.resolve_alias(x);
        y = types.resolve_alias(y);
        const auto &a = types.records[x];
        const auto &b = types.records[y];
        if (x == y || a.kind == HIRType::Kind::Never || b.kind == HIRType::Kind::Never)
            return { Satisfied { } };
        if (open_type(a) || open_type(b))
            return { Deferred { } };
        if (!compatible_shape(a, b))
            return { Unsatisfied { reason } };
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
            return { Unsatisfied { reason } };
        for (std::size_t i = 0; i < a.arguments.size(); ++i) {
            const auto &aarg = a.arguments[i];
            const auto &barg = b.arguments[i];
            if (aarg.is_type() != barg.is_type())
                return { Unsatisfied { reason } };
            if (aarg.is_type()) {
                const auto result = self(aarg.type_id(), barg.type_id(), self);
                if (result.failure())
                    return { Unsatisfied { reason } };
                pending |= result.deferred() != nullptr;
            } else if (!constant(aarg.constant(), barg.constant()))
                return { Unsatisfied { reason } };
        }
        return pending ? ConstraintResult { Deferred { } } : ConstraintResult { Satisfied { } };
    };
    if (kind == BinaryTypeConstraint::Kind::Equal)
        return equal(left, right, equal);
    const auto &type = types.records[types.resolve_alias(left)];
    const auto &target = types.records[types.resolve_alias(right)];
    if (type.kind == HIRType::Kind::Never || types.implicitly_convertible(left, right))
        return { Satisfied { } };
    if (open_type(type) || open_type(target))
        return { Deferred { } };
    if (target.kind == HIRType::Kind::Never)
        return { Unsatisfied { reason } };
    if (type.kind == target.kind
        && (type.kind == HIRType::Kind::Pointer || type.kind == HIRType::Kind::Slice)
        && (!type.read_only || target.read_only))
        return equal(type.arguments.front().type_id(), target.arguments.front().type_id(), equal);
    if (type.kind == HIRType::Kind::Pointer && target.kind == HIRType::Kind::Slice
        && (!type.read_only || target.read_only)) {
        const auto &pointee = types.records[types.resolve_alias(type.arguments.front().type_id())];
        if (pointee.kind == HIRType::Kind::Array)
            return equal(
                pointee.arguments.front().type_id(), target.arguments.front().type_id(), equal);
    }
    return equal(left, right, equal);
}

ConstraintResult check_unary(const UnaryTypeConstraint &constraint, const HIRTypeTable &types)
{
    const auto id = types.resolve_alias(constraint.subject);
    const auto &type = types.records[id];
    if (type.kind == HIRType::Kind::Never)
        return { Satisfied { } };
    if (open_type(type))
        return { Deferred { } };
    const auto decide = [](bool ok) {
        return ok ? ConstraintResult { Satisfied { } }
                  : ConstraintResult { Unsatisfied { ConstraintFailure::TypeMismatch } };
    };
    using Kind = UnaryTypeConstraint::Kind;
    switch (constraint.kind) {
    case Kind::Numeric:
        return decide(types.integer_type(id).has_value() || types.float_type(id).has_value());
    case Kind::Floating:
        return decide(types.float_type(id).has_value());
    case Kind::Integer:
        return decide(types.integer_type(id).has_value());
    case Kind::Pointer:
        return decide(type.kind == HIRType::Kind::Pointer);
    case Kind::Complete:
        return decide(!types.incomplete(id));
    case Kind::NilCompatible:
        return decide(type.kind == HIRType::Kind::Pointer || type.kind == HIRType::Kind::CFunction
            || type.kind == HIRType::Kind::Function || type.kind == HIRType::Kind::Slice);
    }
    std::unreachable();
}

ConstraintResult evidence_result(const InterfaceEvidence &evidence, ConstraintFailure reason)
{
    if (std::holds_alternative<DeferredEvidence>(evidence))
        return { Deferred { } };
    if (const auto *missing = std::get_if<MissingEvidence>(&evidence)) {
        if (missing->failed_common)
            return { Unsatisfied { ConstraintFailure::NoCommonType, missing->failed_common } };
        return { Unsatisfied { reason } };
    }
    return { Satisfied { } };
}
}

ConstraintResult ConstraintEvaluator::evaluate(const Constraint &constraint)
{
    const auto &payload = constraint.payload;
    const auto check
        = [&](std::initializer_list<TypeId> operands, const auto &evaluate) -> ConstraintResult {
        for (auto id : operands)
            if (const auto *failure = std::get_if<FailedType>(&analysis_.inspect(id).computation))
                return { Unsatisfied { ConstraintFailure::NoCommonType, failure->cause } };
        auto result = evaluate();
        if (auto *pending = std::get_if<Deferred>(&result.state)) {
            for (auto id : operands) {
                const auto &info = analysis_.inspect(id);
                if (info.dependent && (pending->types.empty() || pending->types.front() != id)) {
                    pending->types.push_back(id);
                    collect(*pending, info);
                }
            }
            if (pending->types.empty() && !instances_)
                pending->types = operands;
        }
        return result;
    };
    if (const auto *bound = std::get_if<Implements>(&payload))
        return check({ bound->subject, bound->interface }, [&] {
            if (!instances_)
                return ConstraintResult { Deferred { } };
            return evidence_result(
                instances_->resolve(types_, *bound, context_), ConstraintFailure::MissingInstance);
        });
    if (const auto *unary = std::get_if<UnaryTypeConstraint>(&payload))
        return check({ unary->subject }, [&] { return check_unary(*unary, types_); });
    if (const auto *binary = std::get_if<BinaryTypeConstraint>(&payload))
        return check({ binary->left, binary->right }, [&] {
            if (binary->kind != BinaryTypeConstraint::Kind::EqualityComparable)
                return check_binary(*binary, types_);
            static const InterfaceInstances empty;
            return evidence_result((instances_ ? *instances_ : empty)
                                       .resolve_equality(types_, binary->left, binary->right),
                ConstraintFailure::NotComparable);
        });
    return evaluate_constant(types_, constraint);
}

ConstraintResult ConstraintEvaluator::evaluate_constant(
    const HIRTypeTable &types, const Constraint &constraint)
{
    const auto &payload = constraint.payload;
    const auto *binary = std::get_if<BinaryConstantConstraint>(&payload);
    const auto *unary = std::get_if<UnaryConstantConstraint>(&payload);
    const auto &left = binary ? binary->left
        : unary               ? unary->value
                              : std::get<Representable>(payload).value;
    const auto *right = binary ? &binary->right : nullptr;
    using Kind = UnaryConstantConstraint::Kind;

    const auto *representable = std::get_if<Representable>(&payload);
    const auto reason
        = representable ? ConstraintFailure::NotRepresentable : ConstraintFailure::InvalidConstant;
    const auto decide = [&](bool ok) {
        return ok ? ConstraintResult { Satisfied { } }
                  : ConstraintResult { Unsatisfied { reason } };
    };
    const auto defer = [&]() -> ConstraintResult {
        Deferred pending;
        TypeAnalysis analysis(types);
        for (const auto *value : { &left, right })
            if (value && value->dependent()) {
                pending.constants.push_back(*value);
                collect(pending, analysis.inspect(*value));
            }
        if (representable && representable->type < types.records.size()) {
            const auto &info = analysis.inspect(representable->type);
            if (info.dependent || std::holds_alternative<FailedType>(info.computation)) {
                pending.types.push_back(representable->type);
                collect(pending, info);
            }
        }
        return { std::move(pending) };
    };
    if (left.dependent() || (right && right->dependent()))
        return defer();
    if (unary && unary->kind == Kind::Defined && left.kind == ConstantExpression::Kind::Aggregate) {
        const auto complete = [](const ConstantExpression &value, const auto &self) -> bool {
            if (value.kind == ConstantExpression::Kind::Invalid)
                return true;
            if (value.kind != ConstantExpression::Kind::Aggregate)
                return ryo::compiler::evaluate(value).has_value();
            return std::ranges::all_of(value.elements,
                [&](const auto &element) { return element && self(*element, self); });
        };
        return decide(complete(left, complete));
    }
    const auto value = ryo::compiler::evaluate(left);
    if (!value)
        return { Unsatisfied { reason } };
    if (unary && unary->kind == Kind::Defined)
        return { Satisfied { } };
    if (unary && unary->kind == Kind::Boolean)
        return decide(std::holds_alternative<bool>(*value));
    if (binary) {
        const auto other = ryo::compiler::evaluate(*right);
        if (!other)
            return { Unsatisfied { reason } };
        return decide(binary->kind == BinaryConstantConstraint::Kind::Equal ? value == other
                                                                            : value != other);
    }
    const auto *integer = std::get_if<BigInt>(&*value);
    const auto type = representable->type;
    if (type >= types.records.size())
        return { Unsatisfied { reason } };
    const auto &target = types.records[types.resolve_alias(type)];
    if (open_type(target))
        return defer();
    if (types.is_byte_array(type) && std::holds_alternative<std::string>(*value)) {
        const auto length = concrete_integer(*target.array_length);
        if (!length && target.array_length->dependent())
            return defer();
        return decide(length && length->to_uint64() == std::get<std::string>(*value).size());
    }
    if (types.is_byte_slice(type))
        return decide(std::holds_alternative<std::string>(*value));
    if (const auto bits = types.float_type(type)) {
        if (integer)
            return decide(BigFloat::integer_is_exactly_representable(*integer, *bits));
        if (const auto *f = std::get_if<BigFloat>(&*value))
            return decide(!f->rounded(*bits).infinite());
        return { Unsatisfied { reason } };
    }
    if (!integer)
        return { Unsatisfied { reason } };
    const auto &layout = types.records[types.resolve_alias(type)].layout;
    if (!layout || !layout->scalar_signed)
        return { Unsatisfied { reason } };
    const auto bits = layout->pointer_sized ? 64U : layout->scalar_bits.value_or(0);
    return decide(
        *layout->scalar_signed ? integer->fits_signed(bits) : integer->fits_unsigned(bits));
}

void ConstraintSet::add(
    ConstraintPayload payload, const std::vector<SourceSpan> &origins, const HIRTypeTable &types)
{
    Key key { };
    auto &[tag, kind, left, right, a, b] = key;
    tag = payload.index();
    std::visit(
        [&](auto &p) {
            using T = std::decay_t<decltype(p)>;
            if constexpr (requires { p.kind; })
                kind = static_cast<int>(p.kind);
            if constexpr (std::is_same_v<T, Implements>) {
                left = p.subject = types.resolve_alias(p.subject);
                right = p.interface = types.resolve_alias(p.interface);
            } else if constexpr (std::is_same_v<T, UnaryTypeConstraint>)
                left = p.subject = types.resolve_alias(p.subject);
            else if constexpr (std::is_same_v<T, BinaryTypeConstraint>) {
                p.left = types.resolve_alias(p.left);
                p.right = types.resolve_alias(p.right);
                if (p.kind == T::Kind::Equal && p.left > p.right)
                    std::swap(p.left, p.right);
                left = p.left;
                right = p.right;
            } else if constexpr (std::is_same_v<T, BinaryConstantConstraint>) {
                a = p.left.identity();
                b = p.right.identity();
                if (a > b) {
                    std::swap(a, b);
                    std::swap(p.left, p.right);
                }
            } else {
                a = p.value.identity();
                if constexpr (std::is_same_v<T, Representable>)
                    left = p.type = types.resolve_alias(p.type);
            }
        },
        payload);
    const auto [it, inserted] = index_.try_emplace(std::move(key), entries_.size());
    if (inserted) {
        ++revision_;
        entries_.emplace_back(std::move(payload), std::vector<SourceSpan> { });
    }
    auto &existing = entries_[it->second].origins;
    for (const auto &origin : origins)
        if (std::ranges::none_of(existing, [&](const SourceSpan &s) {
                return s.file_index == origin.file_index && s.begin_offset == origin.begin_offset
                    && s.end_offset == origin.end_offset;
            })) {
            existing.push_back(origin);
            ++revision_;
        }
}

void ConstraintSet::substitute(HIRTypeTable &types, TypeSubstitution &substitution)
{
    ConstraintSet result;
    for (auto &entry : entries_) {
        if (const auto *bound = std::get_if<Implements>(&entry.payload)) {
            for (auto requirement : substitution.expand(*bound))
                result.add(requirement, entry.origins, types);
            continue;
        }
        entry.transform([&](TypeId t) { return substitution.apply(t); },
            [&](const ConstantExpression &c) { return substitution.constant(c); });
        result.add(std::move(entry.payload), entry.origins, types);
    }
    *this = std::move(result);
}
}
