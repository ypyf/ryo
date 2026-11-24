#pragma once

#include <cstdint>
#include <optional>

namespace ryo::compiler {

struct TypeLayoutFacts {
    std::optional<std::uint32_t> scalar_bits;
    std::optional<bool> scalar_signed;
    bool scalar_boolean = false;
    bool byte_view = false;
    bool sequence_view = false;
    bool pointer_sized = false;
};

} // namespace ryo::compiler
