#include <ryo/compiler/constant_expression.hpp>

namespace ryo::compiler {

namespace {
std::optional<CompileTimeValue> evaluate_operator(
    ScalarOperator operation, const CompileTimeValue &left, const CompileTimeValue &right)
{
    if (const auto *floating = std::get_if<BigFloat>(&left);
        floating && operation == ScalarOperator::Negate)
        return floating->negated();
    if (std::holds_alternative<BigFloat>(left) || std::holds_alternative<BigFloat>(right)) {
        const auto numeric = [](const CompileTimeValue &value) -> std::optional<BigFloat> {
            if (const auto *f = std::get_if<BigFloat>(&value))
                return *f;
            if (const auto *i = std::get_if<BigInt>(&value))
                return BigFloat(*i);
            return std::nullopt;
        };
        auto a = numeric(left), b = numeric(right);
        if (!a || !b)
            return std::nullopt;
        const auto comparison = a->compare(*b);
        if (operation == ScalarOperator::Equal)
            return comparison == 0;
        if (operation == ScalarOperator::NotEqual)
            return comparison != 0;
        if (operation == ScalarOperator::Less)
            return comparison && *comparison < 0;
        if (operation == ScalarOperator::LessEqual)
            return comparison && *comparison <= 0;
        if (operation == ScalarOperator::Greater)
            return comparison && *comparison > 0;
        if (operation == ScalarOperator::GreaterEqual)
            return comparison && *comparison >= 0;
        if (auto result = a->arithmetic(operation, *b))
            return *result;
        return std::nullopt;
    }
    if (operation == ScalarOperator::Negate || operation == ScalarOperator::BitwiseNot) {
        if (const auto *integer = std::get_if<BigInt>(&left))
            return operation == ScalarOperator::Negate ? -*integer : ~*integer;
        return std::nullopt;
    }
    if (operation == ScalarOperator::LogicalNot) {
        if (const auto *boolean = std::get_if<bool>(&left))
            return !*boolean;
        return std::nullopt;
    }
    const auto *a = std::get_if<BigInt>(&left);
    const auto *b = std::get_if<BigInt>(&right);
    if (a != nullptr && b != nullptr) {
        if (operation == ScalarOperator::Add)
            return *a + *b;
        if (operation == ScalarOperator::Subtract)
            return *a - *b;
        if (operation == ScalarOperator::Multiply)
            return *a * *b;
        if (operation == ScalarOperator::Divide)
            return b->is_zero() ? std::nullopt : std::optional<CompileTimeValue>(*a / *b);
        if (operation == ScalarOperator::Remainder)
            return b->is_zero() ? std::nullopt : std::optional<CompileTimeValue>(*a % *b);
        if (operation == ScalarOperator::BitwiseAnd)
            return *a & *b;
        if (operation == ScalarOperator::BitwiseOr)
            return *a | *b;
        if (operation == ScalarOperator::BitwiseXor)
            return *a ^ *b;
        if (operation == ScalarOperator::ShiftLeft || operation == ScalarOperator::ShiftRight) {
            if (b->is_negative())
                return std::nullopt;
            const auto count = b->to_unsigned_bounded(1'000'000);
            if (!count.has_value())
                return std::nullopt;
            return operation == ScalarOperator::ShiftLeft
                ? CompileTimeValue { a->left_shift(*count) }
                : CompileTimeValue { a->arithmetic_shift_right(*count) };
        }
        if (operation == ScalarOperator::Equal)
            return *a == *b;
        if (operation == ScalarOperator::NotEqual)
            return *a != *b;
        if (operation == ScalarOperator::Less)
            return *a < *b;
        if (operation == ScalarOperator::LessEqual)
            return *a <= *b;
        if (operation == ScalarOperator::Greater)
            return *a > *b;
        if (operation == ScalarOperator::GreaterEqual)
            return *a >= *b;
    }
    const auto *text_left = std::get_if<std::string>(&left);
    const auto *text_right = std::get_if<std::string>(&right);
    if (text_left && text_right) {
        if (operation == ScalarOperator::Add)
            return *text_left + *text_right;
        if (operation == ScalarOperator::Equal)
            return *text_left == *text_right;
        if (operation == ScalarOperator::NotEqual)
            return *text_left != *text_right;
    }
    const auto *x = std::get_if<bool>(&left);
    const auto *y = std::get_if<bool>(&right);
    if (x != nullptr && y != nullptr) {
        if (operation == ScalarOperator::LogicalAnd)
            return *x && *y;
        if (operation == ScalarOperator::LogicalOr)
            return *x || *y;
        if (operation == ScalarOperator::Equal)
            return *x == *y;
        if (operation == ScalarOperator::NotEqual)
            return *x != *y;
    }
    return std::nullopt;
}
}

std::optional<CompileTimeValue> evaluate(const ConstantExpression &expression)
{
    if (expression.kind == ConstantExpression::Kind::Application
        || expression.kind == ConstantExpression::Kind::Projection
        || expression.kind == ConstantExpression::Kind::Slice
        || expression.kind == ConstantExpression::Kind::Invalid)
        return std::nullopt;
    if (expression.kind == ConstantExpression::Kind::Floating)
        return expression.floating;
    if (expression.kind == ConstantExpression::Kind::Deferred)
        return evaluate(*expression.left);
    if (expression.kind == ConstantExpression::Kind::Integer) {
        if (expression.integer_type
            && !(expression.integer_type->is_signed
                    ? expression.integer.fits_signed(expression.integer_type->bits)
                    : expression.integer.fits_unsigned(expression.integer_type->bits)))
            return std::nullopt;
        return expression.integer;
    }
    if (expression.kind == ConstantExpression::Kind::String)
        return expression.bytes;
    if (expression.kind == ConstantExpression::Kind::Boolean)
        return expression.boolean;
    if (expression.kind == ConstantExpression::Kind::Parameter
        || expression.kind == ConstantExpression::Kind::Variable)
        return std::nullopt;
    if (expression.left == nullptr)
        return std::nullopt;
    const auto left = evaluate(*expression.left);
    if (!left.has_value())
        return std::nullopt;
    if (expression.kind == ConstantExpression::Kind::Convert
        || expression.kind == ConstantExpression::Kind::Contextual) {
        if (expression.float_type) {
            std::optional<BigFloat> source;
            if (const auto *f = std::get_if<BigFloat>(&*left))
                source = *f;
            if (const auto *i = std::get_if<BigInt>(&*left))
                source = BigFloat(*i);
            if (!source)
                return std::nullopt;
            if (expression.kind == ConstantExpression::Kind::Contextual
                && std::holds_alternative<BigInt>(*left)
                && expression.left->category() == ConstantExpression::Category::Integer
                && !expression.left->is_typed()
                && !BigFloat::integer_is_exactly_representable(
                    std::get<BigInt>(*left), *expression.float_type))
                return std::nullopt;
            auto result = source->rounded(*expression.float_type);
            if (!expression.left->is_typed() && result.infinite())
                return std::nullopt;
            return result;
        }
        if (const auto *f = std::get_if<BigFloat>(&*left); f && expression.integer_type) {
            if (expression.kind != ConstantExpression::Kind::Convert)
                return std::nullopt;
            const auto integer = f->integer();
            const auto &type = *expression.integer_type;
            if (integer
                && (type.is_signed ? integer->fits_signed(type.bits)
                                   : integer->fits_unsigned(type.bits)))
                return *integer;
            return std::nullopt;
        }
        if (const auto *boolean = std::get_if<bool>(&*left); boolean && expression.integer_type) {
            if (expression.kind != ConstantExpression::Kind::Convert)
                return std::nullopt;
            return BigInt(*boolean ? 1 : 0);
        }
    }
    const auto normalize
        = [&](std::optional<CompileTimeValue> value) -> std::optional<CompileTimeValue> {
        if (value && expression.integer_type)
            if (const auto *integer = std::get_if<BigInt>(&*value))
                return integer->truncate(
                    expression.integer_type->bits, expression.integer_type->is_signed);
        return value;
    };
    if (expression.kind == ConstantExpression::Kind::Contextual) {
        const auto *integer = std::get_if<BigInt>(&*left);
        if (!integer || !expression.integer_type)
            return std::nullopt;
        const auto &type = *expression.integer_type;
        return (type.is_signed ? integer->fits_signed(type.bits)
                               : integer->fits_unsigned(type.bits))
            ? left
            : std::nullopt;
    }
    if (expression.kind == ConstantExpression::Kind::Convert)
        return std::holds_alternative<BigInt>(*left) && expression.integer_type ? normalize(left)
                                                                                : std::nullopt;
    if (expression.kind == ConstantExpression::Kind::Unary)
        return normalize(evaluate_operator(expression.operation, *left, *left));
    if (const auto *boolean = std::get_if<bool>(&*left)) {
        if (expression.operation == ScalarOperator::LogicalAnd && !*boolean)
            return false;
        if (expression.operation == ScalarOperator::LogicalOr && *boolean)
            return true;
    }
    if (expression.right == nullptr)
        return std::nullopt;
    const auto right = evaluate(*expression.right);
    if (right && expression.integer_type
        && (expression.operation == ScalarOperator::ShiftLeft
            || expression.operation == ScalarOperator::ShiftRight)) {
        const auto *count = std::get_if<BigInt>(&*right);
        const auto *value = std::get_if<BigInt>(&*left);
        if (!count || !value || count->is_negative())
            return std::nullopt;
        if (!count->to_unsigned_bounded(expression.integer_type->bits - 1))
            return expression.operation == ScalarOperator::ShiftRight && value->is_negative()
                ? CompileTimeValue { BigInt { -1 } }
                : CompileTimeValue { BigInt { 0 } };
    }
    return right.has_value() ? normalize(evaluate_operator(expression.operation, *left, *right))
                             : std::nullopt;
}

} // namespace ryo::compiler
