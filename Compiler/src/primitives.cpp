#include <ryo/compiler/primitives.hpp>

namespace ryo::compiler {

const std::vector<PrimitiveType> &primitive_types()
{
    static const std::vector<PrimitiveType> types {
        { "i8", { 8U, true }, false, false },
        { "i16", { 16U, true }, false, false },
        { "i32", { 32U, true }, true, false },
        { "i64", { 64U, true }, false, false },
        { "u8", { 8U, false }, false, false },
        { "u16", { 16U, false }, false, false },
        { "u32", { 32U, false }, false, false },
        { "u64", { 64U, false }, false, false },
        { "isize", { std::nullopt, true, false, true }, false, false },
        { "usize", { std::nullopt, false, false, true }, false, false },
        { "f32", { 32U, std::nullopt, false, false, true } },
        { "f64", { 64U, std::nullopt, false, false, true } },
        { "f128", { 128U, std::nullopt, false, false, true } },
        { "bool", { 1U, false, true }, false, true },
        { "__c_char", { 8U, true }, false, false },
        { "__c_long", { 64U, true }, false, false },
        { "__c_ulong", { 64U, false }, false, false },
    };
    return types;
}

} // namespace ryo::compiler
