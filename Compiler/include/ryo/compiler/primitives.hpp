#pragma once

#include <string_view>
#include <vector>

#include <ryo/compiler/type_layout.hpp>

namespace ryo::compiler {

struct PrimitiveType {
    std::string_view name;
    TypeLayoutFacts layout;
    bool default_integer = false;
    bool boolean = false;
    bool string = false;
};

const std::vector<PrimitiveType> &primitive_types();

} // namespace ryo::compiler
