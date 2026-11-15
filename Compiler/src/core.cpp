#include <ryo/compiler/core.hpp>

namespace ryo::compiler {

const std::vector<TypeDecl> &core_declarations()
{
    static const std::vector<TypeDecl> declarations {
        { .kind = TypeDecl::Kind::NewType, .is_primitive = true, .name = "int" },
        { .kind = TypeDecl::Kind::NewType, .is_primitive = true, .name = "bool" },
        { .kind = TypeDecl::Kind::NewType, .is_primitive = true, .name = "string" },
        { .kind = TypeDecl::Kind::NewType, .is_primitive = true, .name = "u8" },
        { .kind = TypeDecl::Kind::Interface, .name = "Copy" },
    };
    return declarations;
}

const PrimitiveType *core_primitive(const TypeDecl &declaration)
{
    const auto &declarations = core_declarations();
    if (&declaration == &declarations[0])
        return &primitive_integer_type();
    if (&declaration == &declarations[1])
        return &primitive_boolean_type();
    if (&declaration == &declarations[2])
        return &primitive_string_type();
    if (&declaration == &declarations[3])
        return &primitive_byte_type();
    return nullptr;
}

} // namespace ryo::compiler
