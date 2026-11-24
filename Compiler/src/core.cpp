#include <ryo/compiler/core.hpp>

namespace ryo::compiler {

const std::vector<TypeDecl> &core_declarations()
{
    static const std::vector<TypeDecl> declarations = [] {
        std::vector<TypeDecl> result;
        for (const auto &primitive : primitive_types())
            result.push_back({ .kind = TypeDecl::Kind::NewType,
                .is_primitive = true, .name = std::string(primitive.name) });
        return result;
    }();
    return declarations;
}

const std::vector<EffectDecl> &core_effects()
{
    static const std::vector<EffectDecl> effects;
    return effects;
}

const std::vector<CoreValue> &core_values()
{
    static const std::vector<CoreValue> values;
    return values;
}

const std::vector<FuncDecl> &core_handler_declarations()
{
    static const std::vector<FuncDecl> handlers;
    return handlers;
}

const PrimitiveType *core_primitive(const TypeDecl &declaration)
{
    if (!declaration.is_primitive)
        return nullptr;
    const auto &declarations = core_declarations();
    const auto &primitives = primitive_types();
    for (std::size_t index = 0; index < declarations.size(); ++index) {
        if (&declaration == &declarations[index])
            return &primitives[index];
    }
    return nullptr;
}

} // namespace ryo::compiler
