#pragma once

#include <string_view>

namespace ryo::compiler {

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

ScalarOperator resolve_scalar_operator(std::string_view spelling, bool unary);

} // namespace ryo::compiler
