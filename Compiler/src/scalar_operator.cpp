#include <ryo/compiler/scalar_operator.hpp>

#include <ryo/compiler/parser.hpp>

namespace ryo::compiler {
namespace {

struct OperatorMapping {
    SyntaxOperator syntax;
    ScalarOperator scalar;
    std::string_view spelling;
    SyntaxOperator assignment = SyntaxOperator::None;
};

constexpr OperatorMapping operators[] {
    { SyntaxOperator::Negate, ScalarOperator::Negate, "-" },
    { SyntaxOperator::BitwiseNot, ScalarOperator::BitwiseNot, "~" },
    { SyntaxOperator::LogicalNot, ScalarOperator::LogicalNot, "!" },
    { SyntaxOperator::LogicalOr, ScalarOperator::LogicalOr, "||" },
    { SyntaxOperator::LogicalAnd, ScalarOperator::LogicalAnd, "&&" },
    { SyntaxOperator::BitwiseOr, ScalarOperator::BitwiseOr, "|", SyntaxOperator::BitwiseOrAssign },
    { SyntaxOperator::BitwiseXor, ScalarOperator::BitwiseXor, "^",
        SyntaxOperator::BitwiseXorAssign },
    { SyntaxOperator::BitwiseAnd, ScalarOperator::BitwiseAnd, "&",
        SyntaxOperator::BitwiseAndAssign },
    { SyntaxOperator::Equal, ScalarOperator::Equal, "==" },
    { SyntaxOperator::NotEqual, ScalarOperator::NotEqual, "!=" },
    { SyntaxOperator::Less, ScalarOperator::Less, "<" },
    { SyntaxOperator::LessEqual, ScalarOperator::LessEqual, "<=" },
    { SyntaxOperator::Greater, ScalarOperator::Greater, ">" },
    { SyntaxOperator::GreaterEqual, ScalarOperator::GreaterEqual, ">=" },
    { SyntaxOperator::ShiftLeft, ScalarOperator::ShiftLeft, "<<", SyntaxOperator::ShiftLeftAssign },
    { SyntaxOperator::ShiftRight, ScalarOperator::ShiftRight, ">>",
        SyntaxOperator::ShiftRightAssign },
    { SyntaxOperator::Add, ScalarOperator::Add, "+", SyntaxOperator::AddAssign },
    { SyntaxOperator::Subtract, ScalarOperator::Subtract, "-", SyntaxOperator::SubtractAssign },
    { SyntaxOperator::Multiply, ScalarOperator::Multiply, "*", SyntaxOperator::MultiplyAssign },
    { SyntaxOperator::Divide, ScalarOperator::Divide, "/", SyntaxOperator::DivideAssign },
    { SyntaxOperator::Remainder, ScalarOperator::Remainder, "%", SyntaxOperator::RemainderAssign },
};

} // namespace

std::string_view scalar_operator_spelling(ScalarOperator operation)
{
    for (const auto &entry : operators)
        if (entry.scalar == operation)
            return entry.spelling;
    return { };
}

ScalarOperator resolve_scalar_operator(SyntaxOperator operation)
{
    if (operation == SyntaxOperator::None)
        return ScalarOperator::None;
    for (const auto &entry : operators)
        if (entry.syntax == operation || entry.assignment == operation)
            return entry.scalar;
    return ScalarOperator::None;
}

} // namespace ryo::compiler
