#pragma once

#include <optional>
#include <variant>

#include <ryo/compiler/big_int.hpp>
#include <ryo/compiler/parser.hpp>

namespace ryo::compiler {

using CompileTimeValue = std::variant<BigInt, bool>;

[[nodiscard]] std::optional<CompileTimeValue> evaluate(const Expr &expression);

} // namespace ryo::compiler
