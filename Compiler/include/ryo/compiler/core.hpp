#pragma once

#include <vector>

#include <ryo/compiler/parser.hpp>
#include <ryo/compiler/primitives.hpp>

namespace ryo::compiler {

const std::vector<TypeDecl> &core_declarations();
const PrimitiveType *core_primitive(const TypeDecl &declaration);

} // namespace ryo::compiler
