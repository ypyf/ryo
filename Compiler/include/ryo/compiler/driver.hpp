#pragma once

#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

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

struct CompileOptions {
    // Project root directory containing ryo.toml.
    std::filesystem::path project_directory;
    // Module directory relative to the project root. Empty selects
    // the project root as the entry module.
    std::filesystem::path entry_module;
    // Root directory for compiler-generated target artifacts.
    std::filesystem::path target_directory;
    std::filesystem::path output;
    EmitKind emit = EmitKind::Executable;
    bool check_unsafe = false;
    bool test_mode = false;
    OptLevel opt_level = OptLevel::O3;
    std::string target_triple;
    std::filesystem::path sysroot;
    std::vector<std::filesystem::path> c_sources;
    std::vector<std::filesystem::path> native_objects;
    std::vector<std::filesystem::path> native_library_files;
    std::vector<std::filesystem::path> include_directories;
    std::vector<std::filesystem::path> library_directories;
    std::vector<std::string> native_c_args;
    std::vector<std::string> native_link_args;
    std::vector<std::string> libraries;
    std::vector<std::string> frameworks;
    bool emit_hir = false;
    std::vector<MirDumpStage> emit_mir;
    bool emit_mir_requested = false;
    bool dump_on_error = false;
};

struct Diagnostic {
    std::filesystem::path file;
    std::size_t line = 0;
    std::size_t column = 0;
    std::string message;
    std::shared_ptr<const std::string> source;
    std::optional<SourceSpan> span;
    std::vector<Diagnostic> notes;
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
