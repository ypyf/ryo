#pragma once

#include <ryo/compiler/big_int.hpp>
#include <variant>

namespace ryo::compiler {
using CompileTimeValue = std::variant<BigInt, bool>;
}
