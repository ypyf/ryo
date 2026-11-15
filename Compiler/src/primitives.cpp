#include <ryo/compiler/primitives.hpp>

namespace ryo::compiler {

const std::vector<PrimitiveType> &primitive_types()
{
    static const std::vector<PrimitiveType> types {
        { TypeLayoutFacts { 64U, true, false, false, false }, true, true, false, false },
        { TypeLayoutFacts { 1U, false, true, false, false }, true, false, true, false },
        { TypeLayoutFacts { std::nullopt, std::nullopt, false, true, false }, true,
            false, false, true },
        { TypeLayoutFacts { 8U, false, false, false, false }, true, false, false, false },
    };
    return types;
}

const PrimitiveType &primitive_integer_type() { return primitive_types()[0]; }
const PrimitiveType &primitive_boolean_type() { return primitive_types()[1]; }
const PrimitiveType &primitive_string_type() { return primitive_types()[2]; }
const PrimitiveType &primitive_byte_type() { return primitive_types()[3]; }

} // namespace ryo::compiler
