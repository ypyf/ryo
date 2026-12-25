#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

#include <ryo/compiler/diagnostics.hpp>
#include <ryo/compiler/ir.hpp>

namespace ryo::compiler {

enum class EmitKind {
    Executable,
    LlvmIr,
    Object,
};

enum class OptLevel {
    O0,
    O1,
    O2,
    O3,
};

enum class BuildMode {
    Debug,
    Release,
};

struct CompileOptions {
    // Project root for source modules and optional ryo.toml configuration.
    std::filesystem::path project_directory = { };
    // Root directory for compiler-generated target artifacts.
    std::filesystem::path target_directory = { };
    std::filesystem::path output = { };
    EmitKind emit = EmitKind::Executable;
    BuildMode build_mode = BuildMode::Debug;
    bool build_mode_explicit = false;
    bool check_unsafe = false;
    bool test_mode = false;
    OptLevel opt_level = OptLevel::O0;
    unsigned codegen_units = 256;
    bool opt_level_explicit = false;
    bool codegen_units_explicit = false;
    ConstantEvaluationLimits constant_limits = { };
    std::string target_triple = { };
    std::filesystem::path sysroot = { };
    std::filesystem::path runtime_library = { };
    std::vector<std::filesystem::path> c_sources = { };
    std::vector<std::filesystem::path> native_objects = { };
    std::vector<std::filesystem::path> native_library_files = { };
    std::vector<std::filesystem::path> include_directories = { };
    std::vector<std::filesystem::path> library_directories = { };
    std::vector<std::string> native_c_args = { };
    std::vector<std::string> native_link_args = { };
    std::vector<std::string> libraries = { };
    std::vector<std::string> frameworks = { };
    bool emit_hir = false;
    std::vector<MirDumpStage> emit_mir = { };
    bool emit_mir_requested = false;
    bool dump_on_error = false;
};

struct CompileResult {
    bool success = false;
    std::filesystem::path output_path;
    std::vector<Diagnostic> diagnostics;
    std::string debug_output;
    std::string error_dump;
};

class Driver {
public:
    [[nodiscard]] static CompileResult compile(const CompileOptions &options);
};

} // namespace ryo::compiler
