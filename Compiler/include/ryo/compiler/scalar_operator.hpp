#pragma once

#include <string_view>

namespace ryo::compiler {

enum class SyntaxOperator;

enum class ScalarOperator {
    None,
    Negate,
    BitwiseNot,
    LogicalNot,
    Add,
    Subtract,
    Multiply,
    Divide,
    Remainder,
    BitwiseAnd,
    BitwiseOr,
    BitwiseXor,
    ShiftLeft,
    ShiftRight,
    Equal,
    NotEqual,
    Less,
    LessEqual,
    Greater,
    GreaterEqual,
    LogicalAnd,
    LogicalOr,
};

enum class ScalarOperatorKind {
    None,
    UnaryInteger,
    UnaryLogical,
    Arithmetic,
    Shift,
    Equality,
    Ordering,
    Logical,
};

[[nodiscard]] constexpr ScalarOperatorKind scalar_operator_kind(ScalarOperator operation)
{
    if (operation == ScalarOperator::Negate || operation == ScalarOperator::BitwiseNot)
        return ScalarOperatorKind::UnaryInteger;
    if (operation == ScalarOperator::LogicalNot)
        return ScalarOperatorKind::UnaryLogical;
    if (operation >= ScalarOperator::Add && operation <= ScalarOperator::BitwiseXor)
        return ScalarOperatorKind::Arithmetic;
    if (operation == ScalarOperator::ShiftLeft || operation == ScalarOperator::ShiftRight)
        return ScalarOperatorKind::Shift;
    if (operation == ScalarOperator::Equal || operation == ScalarOperator::NotEqual)
        return ScalarOperatorKind::Equality;
    if (operation >= ScalarOperator::Less && operation <= ScalarOperator::GreaterEqual)
        return ScalarOperatorKind::Ordering;
    if (operation == ScalarOperator::LogicalAnd || operation == ScalarOperator::LogicalOr)
        return ScalarOperatorKind::Logical;
    return ScalarOperatorKind::None;
}

[[nodiscard]] std::string_view scalar_operator_spelling(ScalarOperator operation);
ScalarOperator resolve_scalar_operator(SyntaxOperator operation);

} // namespace ryo::compiler
