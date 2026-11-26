#pragma once

#include <string>
#include <string_view>

#include <ryo/compiler/ir.hpp>

namespace ryo::compiler {

[[nodiscard]] std::string dump_hir(const HIRProgram &program);
[[nodiscard]] std::string dump_mir(const MirProgram &program, MirDumpStage stage,
    std::optional<FunctionId> function = std::nullopt,
    std::optional<std::string_view> failed_phase = std::nullopt);

} // namespace ryo::compiler
