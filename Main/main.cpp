#include <ryo/compiler/driver.hpp>
#include <ryo/compiler/limits.hpp>

#include <llvm/Support/Program.h>

#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>

namespace {

using ryo::compiler::BuildMode;
using ryo::compiler::CompileOptions;
using ryo::compiler::EmitKind;

struct CommandLine {
    enum class Kind {
        Build,
        Compile,
        Run,
        Test,
        Help,
        Version,
    } kind = Kind::Help;
    CompileOptions compile;
    std::vector<std::string> program_arguments;
};

struct ParseResult {
    bool success = false;
    CommandLine command;
    std::string error;
};

void print_help(std::ostream &output)
{
    output << "Usage: ryo <command> [project-directory] [options]\n\n"
              "Commands:\n"
              "  build                  Build an executable\n"
              "  compile                Compile to an object file\n"
              "  run                    Build and run\n"
              "  test                   Run test blocks\n"
              "  help                   Show this help\n"
              "  version                Show the compiler version\n\n"
              "Arguments:\n"
              "  [project-directory]    Use this directory as the project root;\n"
              "                         path is relative to the current working\n"
              "                         directory unless absolute (default: .)\n"
              "  --                     End options; pass remaining arguments to\n"
              "                         the program (run only)\n\n"
              "Options:\n"
              "  -o <path>              Write the output to path\n"
              "  --target-dir=<path>    Write generated target artifacts below path\n"
              "  --emit=llvm-ir         Emit LLVM IR with `compile` or `test`; skip execution\n"
              "  --target=<triple>      Select the LLVM target (default host)\n"
              "  --sysroot=<path>       Target system root for compiling and linking\n"
              "  --runtime-library=<path> Link a target-specific Ryo runtime archive\n"
              "  --c-source=<path>      Compile and link a C source file (repeatable)\n"
              "  --object=<path>        Link a native object or archive (repeatable)\n"
              "  -I <path>              C header search directory (repeatable)\n"
              "  -L <path>              Native library search directory (repeatable)\n"
              "  -l <name>              Link a native library (repeatable)\n"
              "  --framework=<name>     Link a macOS framework (repeatable)\n"
              "  --debug                 Use the debug profile (defaults to O0, 256 units)\n"
              "  --release               Use the release profile (defaults to O3, 16 units)\n"
              "  --opt-level=<0|1|2|3> Override the selected profile's optimization level\n"
              "  --codegen-units=<N>     Parallel LLVM codegen units (default: 256 debug/test, 16 "
              "release)\n"
              "  --const-depth=<N>     Compile-time evaluation depth (default "
           << ryo::compiler::limits::default_constant_evaluation_depth
           << ")\n"
              "  --const-work=<N>      Compile-time computation budget (default "
           << ryo::compiler::limits::default_constant_evaluation_work
           << ")\n"
              "  --const-instances=<N> Compile-time instance limit (default "
           << ryo::compiler::limits::default_constant_evaluation_instances
           << ")\n"
              "  --const-memory=<N>    Compile-time value budget in bytes (default "
           << ryo::compiler::limits::default_constant_evaluation_memory
           << ")\n"
              "  -check-unsafe          Prove pointer operations statically\n"
              "  --emit-hir             Dump Typed HIR after type checking\n"
              "  --emit-mir=<STAGE>[,<STAGE>...]\n"
              "                         Dump MIR at stages: initial, verified (default verified)\n"
              "  --dump-on-error       Dump failing MIR stage to stderr\n"
              "  -h, --help             Show this help\n";
}

ParseResult parse_command_line(int argc, char **argv)
{
    ParseResult result;
    if (argc < 2) {
        result.command.kind = CommandLine::Kind::Help;
        result.success = true;
        return result;
    }

    const std::string_view command(argv[1]);
    if (command == "help" || command == "--help" || command == "-h") {
        result.command.kind = CommandLine::Kind::Help;
        result.success = true;
        return result;
    }
    if (command == "version" || command == "--version") {
        result.command.kind = CommandLine::Kind::Version;
        result.success = true;
        return result;
    }
    if (command != "build" && command != "compile" && command != "run" && command != "test") {
        result.error = "unknown command: " + std::string(command);
        return result;
    }

    result.command.kind = command == "test" ? CommandLine::Kind::Test
        : command == "run"                  ? CommandLine::Kind::Run
        : command == "compile"              ? CommandLine::Kind::Compile
                                            : CommandLine::Kind::Build;
    result.command.compile.test_mode = result.command.kind == CommandLine::Kind::Test;
    if (result.command.kind == CommandLine::Kind::Compile) {
        result.command.compile.emit = EmitKind::Object;
    }
    std::error_code current_path_error;
    result.command.compile.project_directory = std::filesystem::current_path(current_path_error);
    if (current_path_error) {
        result.error = "cannot determine current directory: " + current_path_error.message();
        return result;
    }
    bool project_seen = false;

    for (int index = 2; index < argc; ++index) {
        const std::string_view argument(argv[index]);
        if (argument == "--") {
            if (result.command.kind != CommandLine::Kind::Run) {
                result.error = "`--` is only valid with `run`";
                return result;
            }
            for (++index; index < argc; ++index) {
                result.command.program_arguments.emplace_back(argv[index]);
            }
            break;
        }
        if (argument == "--help" || argument == "-h") {
            result.command.kind = CommandLine::Kind::Help;
            continue;
        }
        if (argument == "-check-unsafe" || argument == "--check-unsafe") {
            result.command.compile.check_unsafe = true;
            continue;
        }
        if (argument == "--debug" || argument == "--release") {
            result.command.compile.build_mode
                = argument == "--debug" ? BuildMode::Debug : BuildMode::Release;
            result.command.compile.build_mode_explicit = true;
            if (!result.command.compile.opt_level_explicit)
                result.command.compile.opt_level = argument == "--debug"
                    ? ryo::compiler::OptLevel::O0
                    : ryo::compiler::OptLevel::O3;
            if (!result.command.compile.codegen_units_explicit)
                result.command.compile.codegen_units = argument == "--debug" ? 256U : 16U;
            continue;
        }
        if (argument == "--emit-hir") {
            result.command.compile.emit_hir = true;
            continue;
        }
        if (argument == "--emit-mir") {
            result.command.compile.emit_mir_requested = true;
            result.command.compile.emit_mir = { ryo::compiler::MirDumpStage::Verified };
            continue;
        }
        if (argument == "--dump-on-error") {
            result.command.compile.dump_on_error = true;
            continue;
        }
        if (argument.starts_with("--emit-mir=")) {
            result.command.compile.emit_mir_requested = true;
            const auto value = argument.substr(11);
            std::size_t start = 0;
            while (start <= value.size()) {
                const auto end = value.find(',', start);
                const auto name = value.substr(
                    start, end == std::string_view::npos ? value.size() - start : end - start);
                const auto stage = [&]() -> std::optional<ryo::compiler::MirDumpStage> {
                    using Stage = ryo::compiler::MirDumpStage;
                    if (name == "initial")
                        return Stage::Initial;
                    if (name == "verified")
                        return Stage::Verified;
                    return std::nullopt;
                }();
                if (!stage.has_value()) {
                    result.error = "unknown MIR dump stage: " + std::string(name);
                    return result;
                }
                result.command.compile.emit_mir.push_back(*stage);
                if (end == std::string_view::npos)
                    break;
                start = end + 1;
            }
            continue;
        }
        if (argument == "--c-source" || argument.starts_with("--c-source=")
            || argument == "--object" || argument.starts_with("--object=")
            || argument == "--framework" || argument.starts_with("--framework=")
            || argument.starts_with("-I") || argument.starts_with("-L")
            || argument.starts_with("-l")) {
            const auto equals = argument.find('=');
            const bool short_option = argument.starts_with("-I") || argument.starts_with("-L")
                || argument.starts_with("-l");
            const auto option = short_option ? argument.substr(0, 2) : argument.substr(0, equals);
            std::string_view value;
            if (short_option && argument.size() > 2)
                value = argument.substr(2);
            else if (equals != std::string_view::npos)
                value = argument.substr(equals + 1);
            else if (index + 1 < argc)
                value = argv[++index];
            if (value.empty()) {
                result.error = std::string(option) + " requires a value";
                return result;
            }
            auto &options = result.command.compile;
            if (option == "--c-source")
                options.c_sources.emplace_back(value);
            else if (option == "--object")
                options.native_objects.emplace_back(value);
            else if (option == "-I")
                options.include_directories.emplace_back(value);
            else if (option == "-L")
                options.library_directories.emplace_back(value);
            else if (option == "-l")
                options.libraries.emplace_back(value);
            else
                options.frameworks.emplace_back(value);
            continue;
        }
        if (argument == "--target") {
            if (index + 1 >= argc) {
                result.error = "--target requires a target triple";
                return result;
            }
            result.command.compile.target_triple = argv[++index];
            continue;
        }
        if (argument.starts_with("--const-")) {
            const auto separator = argument.find('=');
            const auto name = argument.substr(0, separator);
            std::string_view value;
            if (separator != std::string_view::npos)
                value = argument.substr(separator + 1);
            else if (index + 1 < argc)
                value = argv[++index];
            std::size_t limit = 0;
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), limit);
            if (parsed.ec != std::errc { } || parsed.ptr != value.data() + value.size() || !limit) {
                result.error = std::string(name) + " requires a positive integer";
                return result;
            }
            auto &limits = result.command.compile.constant_limits;
            if (name == "--const-depth")
                limits.depth = limit;
            else if (name == "--const-work")
                limits.work = limit;
            else if (name == "--const-instances")
                limits.instances = limit;
            else if (name == "--const-memory")
                limits.memory = limit;
            else {
                result.error = "unknown option: " + std::string(name);
                return result;
            }
            continue;
        }
        if (argument == "--opt-level" || argument.starts_with("--opt-level=")) {
            std::string_view value;
            if (argument == "--opt-level") {
                if (index + 1 >= argc) {
                    result.error = "--opt-level requires 0, 1, 2, or 3";
                    return result;
                }
                value = argv[++index];
            } else {
                value = argument.substr(12);
            }
            if (value.size() != 1 || value.front() < '0' || value.front() > '3') {
                result.error = "--opt-level requires 0, 1, 2, or 3";
                return result;
            }
            result.command.compile.opt_level
                = static_cast<ryo::compiler::OptLevel>(value.front() - '0');
            result.command.compile.opt_level_explicit = true;
            continue;
        }
        if (argument.starts_with("--target=")) {
            result.command.compile.target_triple = argument.substr(9);
            if (result.command.compile.target_triple.empty()) {
                result.error = "--target requires a target triple";
                return result;
            }
            continue;
        }
        if (argument == "--codegen-units" || argument.starts_with("--codegen-units=")) {
            std::string_view value;
            if (argument == "--codegen-units") {
                if (index + 1 >= argc) {
                    result.error
                        = "--codegen-units requires a positive integer no greater than 256";
                    return result;
                }
                value = argv[++index];
            } else {
                value = argument.substr(16);
            }
            unsigned units = 0;
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), units);
            if (parsed.ec != std::errc { } || parsed.ptr != value.data() + value.size()
                || units == 0 || units > 256) {
                result.error = "--codegen-units requires a positive integer no greater than 256";
                return result;
            }
            result.command.compile.codegen_units = units;
            result.command.compile.codegen_units_explicit = true;
            continue;
        }
        if (argument == "--runtime-library" || argument.starts_with("--runtime-library=")) {
            std::string_view value;
            if (argument == "--runtime-library") {
                if (index + 1 >= argc) {
                    result.error = "--runtime-library requires a path";
                    return result;
                }
                value = argv[++index];
            } else {
                value = argument.substr(18);
            }
            if (value.empty()) {
                result.error = "--runtime-library requires a path";
                return result;
            }
            result.command.compile.runtime_library = value;
            continue;
        }
        if (argument == "--sysroot" || argument.starts_with("--sysroot=")) {
            std::string_view value;
            if (argument == "--sysroot") {
                if (index + 1 >= argc) {
                    result.error = "--sysroot requires a path";
                    return result;
                }
                value = argv[++index];
            } else {
                value = argument.substr(10);
            }
            if (value.empty()) {
                result.error = "--sysroot requires a path";
                return result;
            }
            result.command.compile.sysroot = value;
            continue;
        }
        if (argument == "--target-dir" || argument.starts_with("--target-dir=")) {
            std::string_view value;
            if (argument == "--target-dir") {
                if (index + 1 >= argc) {
                    result.error = "--target-dir requires a path";
                    return result;
                }
                value = argv[++index];
            } else {
                value = argument.substr(13);
            }
            if (value.empty()) {
                result.error = "--target-dir requires a path";
                return result;
            }
            result.command.compile.target_directory = value;
            continue;
        }
        if (argument == "-o") {
            if (++index >= argc) {
                result.error = "-o requires an output path";
                return result;
            }
            result.command.compile.output = argv[index];
            continue;
        }
        if (argument.starts_with("-o=") || (argument.size() > 2 && argument.starts_with("-o"))) {
            result.command.compile.output
                = argument.starts_with("-o=") ? argument.substr(3) : argument.substr(2);
            if (result.command.compile.output.empty()) {
                result.error = "-o requires an output path";
                return result;
            }
            continue;
        }
        if (argument.starts_with("--emit=")) {
            if (result.command.kind != CommandLine::Kind::Compile
                && result.command.kind != CommandLine::Kind::Test) {
                result.error = "--emit is only valid with `compile` or `test`";
                return result;
            }
            const auto value = argument.substr(7);
            if (value == "llvm-ir") {
                result.command.compile.emit = EmitKind::LlvmIr;
            } else {
                result.error = "unknown emit kind: " + std::string(value);
                return result;
            }
            continue;
        }
        if (!argument.empty() && argument.front() == '-') {
            result.error = "unknown option: " + std::string(argument);
            return result;
        }
        if (project_seen) {
            result.error = "multiple project directory arguments were provided";
            return result;
        }
        result.command.compile.project_directory = argument;
        project_seen = true;
    }

    result.success = true;
    return result;
}

} // namespace

int main(int argc, char **argv)
{
    const auto parsed = parse_command_line(argc, argv);
    if (!parsed.success) {
        std::cerr << "ryo: " << parsed.error << "\n\n";
        print_help(std::cerr);
        return EXIT_FAILURE;
    }
    if (parsed.command.kind == CommandLine::Kind::Help) {
        print_help(std::cout);
        return EXIT_SUCCESS;
    }
    if (parsed.command.kind == CommandLine::Kind::Version) {
        std::cout << "ryo 0.1.0\n";
        return EXIT_SUCCESS;
    }

    const auto result = ryo::compiler::Driver::compile(parsed.command.compile);
    if (!result.debug_output.empty())
        std::cout << result.debug_output;
    if (!result.error_dump.empty())
        std::cerr << result.error_dump;
    for (const auto &diagnostic : result.diagnostics) {
        ryo::compiler::print_diagnostic(std::cerr, diagnostic);
    }
    if (!result.success)
        return EXIT_FAILURE;
    if (parsed.command.compile.emit != EmitKind::Executable
        || (parsed.command.kind != CommandLine::Kind::Run
            && parsed.command.kind != CommandLine::Kind::Test))
        return EXIT_SUCCESS;
    if (result.output_path.empty()) {
        std::cerr << "ryo: compiler did not produce an executable path\n";
        return EXIT_FAILURE;
    }

    std::vector<std::string> argument_storage;
    argument_storage.reserve(parsed.command.program_arguments.size() + 1);
    argument_storage.push_back(result.output_path.string());
    for (const auto &argument : parsed.command.program_arguments)
        argument_storage.push_back(argument);
    std::vector<llvm::StringRef> arguments;
    arguments.reserve(argument_storage.size());
    for (const auto &argument : argument_storage)
        arguments.emplace_back(argument);
    const auto status = llvm::sys::ExecuteAndWait(argument_storage.front(), arguments);
    if (status < 0) {
        std::cerr << "ryo: failed to run " << result.output_path.string() << '\n';
        return EXIT_FAILURE;
    }
    return status;
}
