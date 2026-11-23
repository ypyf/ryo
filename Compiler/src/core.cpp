#include <ryo/compiler/core.hpp>

namespace ryo::compiler {

const std::vector<TypeDecl> &core_declarations()
{
    static const std::vector<TypeDecl> declarations = [] {
        std::vector<TypeDecl> result;
        for (const auto &primitive : primitive_types())
            result.push_back({ .kind = TypeDecl::Kind::NewType,
                .is_primitive = true, .name = std::string(primitive.name) });
        result.push_back({ .kind = TypeDecl::Kind::Struct, .name = "HeapAlloc" });
        return result;
    }();
    return declarations;
}

const std::vector<EffectDecl> &core_effects()
{
    static const std::vector<EffectDecl> effects = [] {
        const auto named = [](std::string name) {
            return TypeExpr { TypeExpr::Kind::Named, std::move(name), { }, { } };
        };
        const auto pointer = [](std::string name) {
            return TypeExpr { TypeExpr::Kind::Pointer, std::move(name), { }, { } };
        };
        EffectDecl alloc;
        alloc.name = "Alloc";
        alloc.operations.push_back({ .name = "alloc",
            .parameters = {
                Parameter { .name = "size", .type = named("usize") },
                Parameter { .name = "alignment", .type = named("usize") },
            },
            .return_type = pointer("u8") });
        alloc.operations.push_back({ .name = "free",
            .parameters = {
                Parameter { .name = "pointer", .type = pointer("u8") },
            } });
        return std::vector<EffectDecl> { std::move(alloc) };
    }();
    return effects;
}

const std::vector<CoreValue> &core_values()
{
    static const std::vector<CoreValue> values = {
        { "HeapAlloc", "HeapAlloc" },
    };
    return values;
}

const std::vector<FuncDecl> &core_handler_declarations()
{
    static const std::vector<FuncDecl> handlers = [] {
        const auto named = [](std::string name) {
            return TypeExpr { TypeExpr::Kind::Named, std::move(name), { }, { } };
        };
        const auto pointer = [](std::string name) {
            return TypeExpr { TypeExpr::Kind::Pointer, std::move(name), { }, { } };
        };
        const auto receiver = [&] {
            return Parameter { .name = "self", .type = named("HeapAlloc") };
        };
        FuncDecl alloc;
        alloc.receiver = receiver();
        alloc.name = "alloc";
        alloc.parameters = {
            Parameter { .name = "size", .type = named("usize") },
            Parameter { .name = "alignment", .type = named("usize") },
        };
        alloc.return_type = pointer("u8");
        alloc.is_handler = true;
        alloc.native_implementation = NativeImplementation { "ryo_alloc", { 0, 1 }, true };

        FuncDecl free;
        free.receiver = receiver();
        free.name = "free";
        free.parameters = {
            Parameter { .name = "pointer", .type = pointer("u8") },
        };
        free.is_handler = true;
        free.native_implementation = NativeImplementation { "ryo_release", { 0 }, false };
        std::vector<FuncDecl> result;
        result.reserve(2);
        result.push_back(std::move(alloc));
        result.push_back(std::move(free));
        return result;
    }();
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
