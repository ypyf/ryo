#include <ryo/compiler/core.hpp>

namespace ryo::compiler {

const std::vector<TypeDecl> &core_declarations()
{
    static const std::vector<TypeDecl> declarations = [] {
        std::vector<TypeDecl> result;
        for (const auto &primitive : primitive_types())
            result.push_back({ .kind = primitive.name.starts_with("__c_") ? TypeDecl::Kind::Alias
                                                                          : TypeDecl::Kind::NewType,
                .name = std::string(primitive.name) });
        return result;
    }();
    return declarations;
}

const PrimitiveType *core_primitive(const TypeDecl &declaration)
{
    const auto &declarations = core_declarations();
    const auto &primitives = primitive_types();
    for (std::size_t index = 0; index < declarations.size(); ++index) {
        if (&declaration == &declarations[index])
            return &primitives[index];
    }
    return nullptr;
}

} // namespace ryo::compiler
