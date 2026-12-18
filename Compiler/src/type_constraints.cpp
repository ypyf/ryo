#include <ryo/compiler/interface_instances.hpp>
#include <ryo/compiler/type_constraints.hpp>

#include <algorithm>

namespace ryo::compiler {

namespace {
enum class Decision { Yes, No, Pending };
Decision decide(bool value) { return value ? Decision::Yes : Decision::No; }
Decision check_type(const Constraint &constraint, HIRTypeTable &types)
{
    const auto &payload = constraint.payload;
    const auto left = constraint.left_type();
    const auto open = [&](TypeId id) {
        const auto &type = types.records[types.resolve_alias(id)];
        return type.parameter || type.kind == HIRType::Kind::Inference
            || type.kind == HIRType::Kind::Common;
    };
    const auto equal = [&](TypeId x, TypeId y, const auto &self) -> Decision {
        x = types.resolve_alias(x);
        y = types.resolve_alias(y);
        const auto &a = types.records[x];
        const auto &b = types.records[y];
        if (x == y || a.kind == HIRType::Kind::Never || b.kind == HIRType::Kind::Never)
            return Decision::Yes;
        if (open(x) || open(y))
            return Decision::Pending;
        if (!compatible_shape(a, b))
            return Decision::No;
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
            return Decision::No;
        for (std::size_t i = 0; i < a.arguments.size(); ++i) {
            const auto &aarg = a.arguments[i];
            const auto &barg = b.arguments[i];
            if (aarg.is_type() != barg.is_type())
                return Decision::No;
            if (aarg.is_type()) {
                const auto result = self(aarg.type_id(), barg.type_id(), self);
                if (result == Decision::No)
                    return Decision::No;
                pending |= result == Decision::Pending;
            } else if (!constant(aarg.constant(), barg.constant()))
                return Decision::No;
        }
        return pending ? Decision::Pending : Decision::Yes;
    };
    const auto id = types.resolve_alias(left);
    const auto &type = types.records[id];
    if (type.kind == HIRType::Kind::Never)
        return Decision::Yes;
    if (auto b = std::get_if<BinaryTypeConstraint>(&payload)) {
        const auto right = b->right;
        using Kind = BinaryTypeConstraint::Kind;
        switch (b->kind) {
        case Kind::EqualityComparable:
            std::unreachable();
        case Kind::Equal:
            return equal(left, right, equal);
        case Kind::Convertible: {
            if (types.implicitly_convertible(left, right))
                return Decision::Yes;
            if (open(left) || open(right))
                return Decision::Pending;
            const auto &target = types.records[types.resolve_alias(right)];
            if (target.kind == HIRType::Kind::Never)
                return Decision::No;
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
                    return equal(pointee.arguments.front().type_id(),
                        target.arguments.front().type_id(), equal);
            }
            return equal(left, right, equal);
        }
        }
    }
    using Kind = UnaryTypeConstraint::Kind;
    if (open(id))
        return Decision::Pending;
    switch (std::get<UnaryTypeConstraint>(payload).kind) {
    case Kind::Numeric:
        return decide(types.integer_type(id).has_value() || types.float_type(id).has_value());
    case Kind::Floating:
        return decide(types.float_type(id).has_value());
    case Kind::Integer:
        return decide(types.integer_type(id).has_value());
    case Kind::Pointer:
        return decide(type.kind == HIRType::Kind::Pointer);
    case Kind::NilCompatible:
        return decide(type.kind == HIRType::Kind::Pointer || type.kind == HIRType::Kind::CFunction
            || type.kind == HIRType::Kind::Function || type.kind == HIRType::Kind::Slice);
    }
    return Decision::No;
}

Decision check_constant(const Constraint &constraint, const HIRTypeTable &types)
{
    const auto &payload = constraint.payload;
    const auto *binary = std::get_if<BinaryConstantConstraint>(&payload);
    const auto *unary = std::get_if<UnaryConstantConstraint>(&payload);
    const auto &left = binary ? binary->left
        : unary               ? unary->value
                              : std::get<Representable>(payload).value;
    const auto *right = binary ? &binary->right : nullptr;
    using Kind = UnaryConstantConstraint::Kind;
    if (left.dependent() || (right && right->dependent()))
        return Decision::Pending;
    if (constraint.is(Kind::Defined) && left.kind == ConstantExpression::Kind::Aggregate) {
        const auto complete = [](const ConstantExpression &value, const auto &self) -> bool {
            if (value.kind != ConstantExpression::Kind::Aggregate)
                return evaluate(value).has_value();
            return std::ranges::all_of(value.elements,
                [&](const auto &element) { return element && self(*element, self); });
        };
        return decide(complete(left, complete));
    }
    const auto value = evaluate(left);
    if (!value)
        return Decision::No;
    if (constraint.is(Kind::Defined))
        return Decision::Yes;
    if (constraint.is(Kind::Boolean))
        return decide(std::holds_alternative<bool>(*value));
    if (binary) {
        const auto other = evaluate(*right);
        if (!other)
            return Decision::No;
        return decide(binary->kind == BinaryConstantConstraint::Kind::Equal ? value == other
                                                                            : value != other);
    }
    const auto *integer = std::get_if<BigInt>(&*value);
    const auto type = std::get<Representable>(payload).type;
    if (type >= types.records.size())
        return Decision::No;
    const auto &target = types.records[types.resolve_alias(type)];
    if (target.parameter || target.kind == HIRType::Kind::Inference
        || target.kind == HIRType::Kind::Common)
        return Decision::Pending;
    if (types.is_byte_array(type) && std::holds_alternative<std::string>(*value)) {
        const auto length = concrete_integer(*target.array_length);
        if (!length && target.array_length->dependent())
            return Decision::Pending;
        return decide(length && length->to_uint64() == std::get<std::string>(*value).size());
    }
    if (types.is_byte_slice(type))
        return decide(std::holds_alternative<std::string>(*value));
    if (const auto bits = types.float_type(type)) {
        if (integer)
            return decide(BigFloat::integer_is_exactly_representable(*integer, *bits));
        if (const auto *f = std::get_if<BigFloat>(&*value))
            return decide(!f->rounded(*bits).infinite());
        return Decision::No;
    }
    if (!integer)
        return Decision::No;
    const auto &layout = types.records[types.resolve_alias(type)].layout;
    if (!layout || !layout->scalar_signed)
        return Decision::No;
    const auto bits = layout->pointer_sized ? 64U : layout->scalar_bits.value_or(0);
    return decide(
        *layout->scalar_signed ? integer->fits_signed(bits) : integer->fits_unsigned(bits));
}

Decision evidence_result(const InterfaceEvidence &evidence)
{
    if (std::holds_alternative<DeferredEvidence>(evidence))
        return Decision::Pending;
    return std::holds_alternative<MissingEvidence>(evidence) ? Decision::No : Decision::Yes;
}
}
ConstraintResult ConstraintEvaluator::evaluate(const Constraint &constraint)
{
    Deferred dependencies;
    std::optional<TypeId> failed;
    const auto inspect = [&](TypeId id) {
        const auto &info = analysis_.inspect(id);
        if (const auto *failure = std::get_if<FailedType>(&info.computation); failure && !failed)
            failed = failure->cause;
        if (info.dependent) {
            dependencies.types.push_back(id);
            dependencies.inference |= info.inference;
            dependencies.rigid |= info.rigid;
            dependencies.pending_common |= info.pending_common;
        }
    };
    const auto &payload = constraint.payload;
    const auto *bound = std::get_if<Implements>(&payload);
    const bool type = std::holds_alternative<UnaryTypeConstraint>(payload)
        || std::holds_alternative<BinaryTypeConstraint>(payload);
    if (bound) {
        inspect(bound->subject);
        inspect(bound->interface);
    } else if (type) {
        inspect(constraint.left_type());
        if (auto right = constraint.right_type())
            inspect(*right);
    }
    if (failed)
        return { Unsatisfied { ConstraintFailure::NoCommonType, failed } };
    auto reason = ConstraintFailure::TypeMismatch;
    Decision decision;
    if (bound) {
        reason = ConstraintFailure::MissingInstance;
        decision = instances_ ? evidence_result(instances_->resolve(types_, *bound, context_))
                              : Decision::Pending;
        if (!instances_ && dependencies.types.empty())
            dependencies.types = { bound->subject, bound->interface };
    } else if (constraint.is(BinaryTypeConstraint::Kind::EqualityComparable)) {
        const auto &comparison = std::get<BinaryTypeConstraint>(payload);
        const auto left = comparison.left, right = comparison.right;
        static const InterfaceInstances empty;
        decision = evidence_result(
            (instances_ ? *instances_ : empty).resolve_equality(types_, left, right));
        reason = ConstraintFailure::NotComparable;
        if (decision == Decision::No && equality_kind(types_, left, left) == EqualityKind::Intrinsic
            && equality_kind(types_, right, right) == EqualityKind::Intrinsic) {
            const auto &common = analysis_.inspect(types_.common_type(left, right)).computation;
            if (const auto *failure = std::get_if<FailedType>(&common))
                return { Unsatisfied { ConstraintFailure::NoCommonType, failure->cause } };
        }
    } else if (type) {
        decision = check_type(constraint, types_);
        if (constraint.is(BinaryTypeConstraint::Kind::Convertible))
            reason = ConstraintFailure::NotConvertible;
    } else {
        return evaluate_constant(types_, constraint);
    }
    if (decision == Decision::Yes)
        return { Satisfied { } };
    if (decision == Decision::Pending)
        return { std::move(dependencies) };
    return { Unsatisfied { reason } };
}
ConstraintResult ConstraintEvaluator::evaluate_constant(
    const HIRTypeTable &types, const Constraint &constraint)
{
    const auto &payload = constraint.payload;
    const auto *representable = std::get_if<Representable>(&payload);
    Deferred dependencies;
    const auto decision = check_constant(constraint, types);
    const auto reason
        = representable ? ConstraintFailure::NotRepresentable : ConstraintFailure::InvalidConstant;
    if (decision == Decision::Pending) {
        const auto collect = [&](const ConstantExpression &c) {
            if (c.dependent()) {
                dependencies.constants.push_back(c);
                dependencies.inference |= c.kind == ConstantExpression::Kind::Variable;
                dependencies.rigid |= c.kind == ConstantExpression::Kind::Parameter;
            }
        };
        if (auto binary = std::get_if<BinaryConstantConstraint>(&payload)) {
            collect(binary->left);
            collect(binary->right);
        } else if (representable) {
            collect(representable->value);
            if (representable->type < types.records.size()) {
                const auto info = TypeAnalysis(types).inspect(representable->type);
                if (info.dependent || std::holds_alternative<FailedType>(info.computation)) {
                    dependencies.types.push_back(representable->type);
                    dependencies.inference |= info.inference;
                    dependencies.rigid |= info.rigid;
                    dependencies.pending_common = info.pending_common;
                }
            }
        } else
            collect(std::get<UnaryConstantConstraint>(payload).value);
    }
    if (decision == Decision::Yes)
        return { Satisfied { } };
    if (decision == Decision::Pending)
        return { std::move(dependencies) };
    return { Unsatisfied { reason } };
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
    transform(
        types, [&](TypeId t) { return substitution.apply(t); },
        [&](const ConstantExpression &c) { return substitution.constant(c); });
}
}
