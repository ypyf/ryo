#pragma once

#include <optional>

#include <ryo/compiler/constant_expression.hpp>
#include <ryo/compiler/parser.hpp>

namespace ryo::compiler {

[[nodiscard]] std::optional<CompileTimeValue> evaluate(const Expr &expression);

} // namespace ryo::compiler
