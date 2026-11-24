#include <ryo/compiler/primitives.hpp>

namespace ryo::compiler {

const std::vector<PrimitiveType> &primitive_types()
{
    static const std::vector<PrimitiveType> types {
        { "i8", { 8U, true }, false, false, false },
        { "i16", { 16U, true }, false, false, false },
        { "i32", { 32U, true }, false, false, false },
        { "i64", { 64U, true }, false, false, false },
        { "u8", { 8U, false }, false, false, false },
        { "u16", { 16U, false }, false, false, false },
        { "u32", { 32U, false }, false, false, false },
        { "u64", { 64U, false }, false, false, false },
        { "isize", { std::nullopt, true, false, false, false, true }, true, false, false },
        { "usize", { std::nullopt, false, false, false, false, true }, false, false, false },
        { "bool", { 1U, false, true }, false, true, false },
        { "string", { std::nullopt, std::nullopt, false, true }, false, false, true },
    };
    return types;
}

} // namespace ryo::compiler
