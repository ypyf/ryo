#pragma once

#include <ryo/compiler/big_int.hpp>
#include <ryo/compiler/big_float.hpp>
#include <string>
#include <variant>

namespace ryo::compiler {
using CompileTimeValue = std::variant<BigInt, bool, std::string, BigFloat>;
}
