#include <ryo/compiler/constant_evaluator.hpp>

namespace ryo::compiler {

std::optional<CompileTimeValue> evaluate(const Expr &expression)
{
    if (expression.kind == Expr::Kind::Integer)
        return expression.integer_value.has_value()
            ? std::optional<CompileTimeValue> { *expression.integer_value }
            : std::nullopt;
    if (expression.kind == Expr::Kind::Boolean)
        return CompileTimeValue { expression.value == "true" };
    if (expression.kind == Expr::Kind::Unary && expression.children.size() == 1
        && (expression.value == "-" || expression.value == "~" || expression.value == "!")) {
        const auto operand = evaluate(*expression.children.front());
        if (!operand.has_value())
            return std::nullopt;
        if (const auto *integer = std::get_if<BigInt>(&*operand)) {
            if (expression.value == "-")
                return CompileTimeValue { -*integer };
            if (expression.value == "~")
                return CompileTimeValue { ~*integer };
        }
        if (const auto *boolean = std::get_if<bool>(&*operand); boolean && expression.value == "!")
            return CompileTimeValue { !*boolean };
        return std::nullopt;
    }
    if (expression.kind != Expr::Kind::Binary || expression.children.size() != 2)
        return std::nullopt;
    const auto left = evaluate(*expression.children[0]);
    const auto right = evaluate(*expression.children[1]);
    if (!left.has_value() || !right.has_value())
        return std::nullopt;
    const auto *a = std::get_if<BigInt>(&*left);
    const auto *b = std::get_if<BigInt>(&*right);
    if (!a || !b)
        return std::nullopt;
    if (expression.value == "+")
        return CompileTimeValue { *a + *b };
    if (expression.value == "-")
        return CompileTimeValue { *a - *b };
    if (expression.value == "*")
        return CompileTimeValue { *a * *b };
    if (expression.value == "/")
        return b->is_zero() ? std::nullopt : std::optional<CompileTimeValue> { *a / *b };
    if (expression.value == "%")
        return b->is_zero() ? std::nullopt : std::optional<CompileTimeValue> { *a % *b };
    if (expression.value == "&")
        return CompileTimeValue { *a & *b };
    if (expression.value == "|")
        return CompileTimeValue { *a | *b };
    if (expression.value == "^")
        return CompileTimeValue { *a ^ *b };
    if (expression.value == "<<" || expression.value == ">>") {
        if (b->is_negative())
            return std::nullopt;
        const auto count = b->to_unsigned_bounded(1'000'000);
        if (!count.has_value())
            return std::nullopt;
        return expression.value == "<<" ? CompileTimeValue { a->left_shift(*count) }
                                         : CompileTimeValue { a->arithmetic_shift_right(*count) };
    }
    if (expression.value == "==")
        return CompileTimeValue { *a == *b };
    if (expression.value == "!=")
        return CompileTimeValue { *a != *b };
    if (expression.value == "<")
        return CompileTimeValue { *a < *b };
    if (expression.value == "<=")
        return CompileTimeValue { *a <= *b };
    if (expression.value == ">")
        return CompileTimeValue { *a > *b };
    if (expression.value == ">=")
        return CompileTimeValue { *a >= *b };
    return std::nullopt;
}

} // namespace ryo::compiler
