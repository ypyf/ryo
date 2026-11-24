#pragma once

#include <string>
#include <vector>

#include <ryo/compiler/parser.hpp>
#include <ryo/compiler/primitives.hpp>

namespace ryo::compiler {

const std::vector<TypeDecl> &core_declarations();
const std::vector<EffectDecl> &core_effects();
struct CoreValue {
    std::string name;
    std::string type;
};

const std::vector<CoreValue> &core_values();
const std::vector<FuncDecl> &core_handler_declarations();
const PrimitiveType *core_primitive(const TypeDecl &declaration);

} // namespace ryo::compiler
