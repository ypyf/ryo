#include <ryo/compiler/scalar_operator.hpp>

namespace ryo::compiler {

ScalarOperator resolve_scalar_operator(std::string_view spelling, bool unary)
{
    if (spelling == "-")
        return unary ? ScalarOperator::Negate : ScalarOperator::Subtract;
    if (spelling == "~")
        return ScalarOperator::BitwiseNot;
    if (spelling == "!")
        return ScalarOperator::LogicalNot;
    if (spelling == "+")
        return ScalarOperator::Add;
    if (spelling == "*")
        return ScalarOperator::Multiply;
    if (spelling == "/")
        return ScalarOperator::Divide;
    if (spelling == "%")
        return ScalarOperator::Remainder;
    if (spelling == "&")
        return ScalarOperator::BitwiseAnd;
    if (spelling == "|")
        return ScalarOperator::BitwiseOr;
    if (spelling == "^")
        return ScalarOperator::BitwiseXor;
    if (spelling == "<<")
        return ScalarOperator::ShiftLeft;
    if (spelling == ">>")
        return ScalarOperator::ShiftRight;
    if (spelling == "==")
        return ScalarOperator::Equal;
    if (spelling == "!=")
        return ScalarOperator::NotEqual;
    if (spelling == "<")
        return ScalarOperator::Less;
    if (spelling == "<=")
        return ScalarOperator::LessEqual;
    if (spelling == ">")
        return ScalarOperator::Greater;
    if (spelling == ">=")
        return ScalarOperator::GreaterEqual;
    if (spelling == "&&")
        return ScalarOperator::LogicalAnd;
    if (spelling == "||")
        return ScalarOperator::LogicalOr;
    return ScalarOperator::None;
}

} // namespace ryo::compiler
