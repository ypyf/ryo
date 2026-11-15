#pragma once

#include <vector>

#include <ryo/compiler/type_layout.hpp>

namespace ryo::compiler {

struct PrimitiveType {
    TypeLayoutFacts layout;
    bool copy = false;
    bool default_integer = false;
    bool boolean = false;
    bool string = false;
};

const std::vector<PrimitiveType> &primitive_types();
const PrimitiveType &primitive_integer_type();
const PrimitiveType &primitive_boolean_type();
const PrimitiveType &primitive_string_type();
const PrimitiveType &primitive_byte_type();

} // namespace ryo::compiler
