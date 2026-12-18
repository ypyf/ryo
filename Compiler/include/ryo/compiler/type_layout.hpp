#pragma once

#include <cstdint>
#include <optional>

namespace ryo::compiler {

struct TypeLayoutFacts {
    std::optional<std::uint32_t> scalar_bits = std::nullopt;
    std::optional<bool> scalar_signed = std::nullopt;
    bool scalar_boolean = false;
    bool pointer_sized = false;
    bool scalar_floating = false;
};

} // namespace ryo::compiler
