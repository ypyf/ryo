#include <ryo/compiler/constant_evaluator.hpp>

namespace ryo::compiler {

namespace {
std::optional<CompileTimeValue> evaluate_operator(
    ScalarOperator operation, const CompileTimeValue &left, const CompileTimeValue &right)
{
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
    if (expression.kind == ConstantExpression::Kind::Integer) {
        if (expression.integer_type
            && !(expression.integer_type->is_signed
                    ? expression.integer.fits_signed(expression.integer_type->bits)
                    : expression.integer.fits_unsigned(expression.integer_type->bits)))
            return std::nullopt;
        return expression.integer;
    }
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

std::optional<CompileTimeValue> evaluate(const Expr &expression)
{
    if (expression.kind == Expr::Kind::Integer)
        return expression.integer_value
            ? std::optional<CompileTimeValue> { *expression.integer_value }
            : std::nullopt;
    if (expression.kind == Expr::Kind::Boolean)
        return expression.value == "true";
    if (expression.kind != Expr::Kind::Unary && expression.kind != Expr::Kind::Binary)
        return std::nullopt;
    if (expression.children.empty())
        return std::nullopt;
    const auto left = evaluate(*expression.children[0]);
    if (!left)
        return std::nullopt;
    const auto operation
        = resolve_scalar_operator(expression.value, expression.kind == Expr::Kind::Unary);
    if (expression.kind == Expr::Kind::Unary)
        return evaluate_operator(operation, *left, *left);
    if (const auto *boolean = std::get_if<bool>(&*left)) {
        if (operation == ScalarOperator::LogicalAnd && !*boolean)
            return false;
        if (operation == ScalarOperator::LogicalOr && *boolean)
            return true;
    }
    if (expression.children.size() != 2)
        return std::nullopt;
    const auto right = evaluate(*expression.children[1]);
    return right ? evaluate_operator(operation, *left, *right) : std::nullopt;
}

} // namespace ryo::compiler
