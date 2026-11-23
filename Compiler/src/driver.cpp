#include <ryo/compiler/debug_dump.hpp>
#include <ryo/compiler/driver.hpp>
#include <ryo/compiler/ir.hpp>
#include <ryo/compiler/lexer.hpp>
#include <ryo/compiler/llvm_backend.hpp>
#include <ryo/compiler/parser.hpp>
#include <ryo/compiler/semantic.hpp>

#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Program.h>
#include <llvm/TargetParser/Host.h>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>

namespace ryo::compiler {
namespace {

using std::filesystem::path;

[[nodiscard]] Diagnostic error(std::string message, path file = { }, std::size_t line = 0,
    std::size_t column = 0, std::shared_ptr<const std::string> source = nullptr,
    std::optional<SourceSpan> span = std::nullopt)
{
    Diagnostic result;
    result.file = std::move(file);
    result.line = line;
    result.column = column;
    result.message = std::move(message);
    result.source = std::move(source);
    result.span = span;
    return result;
}

void set_source_location(Diagnostic &diagnostic)
{
    if (!diagnostic.source || !diagnostic.span.has_value())
        return;
    const auto &source = *diagnostic.source;
    const auto offset = std::min(diagnostic.span->begin_offset, source.size());
    diagnostic.line = 1;
    diagnostic.column = 1;
    for (std::size_t index = 0; index < offset; ++index) {
        if (source[index] == '\n') {
            ++diagnostic.line;
            diagnostic.column = 1;
        } else {
            ++diagnostic.column;
        }
    }
}

[[nodiscard]] bool is_source_file(const path &file)
{
    const auto name = file.filename().string();
    return !name.empty() && name.front() != '.' && file.extension() == ".ryo";
}

[[nodiscard]] bool has_package_main_header(const std::string &source)
{
    const auto end = source.find('\n');
    const auto line_end = end == std::string::npos ? source.size() : end;
    const auto line = source.substr(0, line_end);
    const auto content_end = !line.empty() && line.back() == '\r' ? line.size() - 1 : line.size();
    const auto header = line.substr(0, content_end);
    return header.starts_with("package main")
        && (header.size() == 12 || header[12] == ';' || header[12] == ' ' || header[12] == '\t');
}

[[nodiscard]] std::vector<path> source_files(const path &directory, std::error_code &ec)
{
    std::vector<path> files;
    for (const auto &entry : std::filesystem::directory_iterator(directory, ec)) {
        if (ec) {
            return { };
        }
        std::error_code status_error;
        if (entry.is_regular_file(status_error) && !status_error && is_source_file(entry.path())) {
            files.push_back(entry.path());
        }
    }
    std::ranges::sort(files);
    return files;
}

[[nodiscard]] std::string selected_target(const CompileOptions &options)
{
    return options.target_triple.empty() ? llvm::sys::getDefaultTargetTriple()
                                         : options.target_triple;
}

[[nodiscard]] std::string target_directory_name(std::string triple)
{
    for (auto &character : triple) {
        if (!(std::isalnum(static_cast<unsigned char>(character)) || character == '.')) {
            character = '_';
        }
    }
    return triple;
}

[[nodiscard]] std::optional<path> runtime_source()
{
    const auto executable = llvm::sys::fs::getMainExecutable("",
        reinterpret_cast<void *>(&runtime_source));
    if (executable.empty())
        return std::nullopt;
    return path(executable).parent_path().parent_path() / "share" / "ryo" / "runtime"
        / "ryo_runtime.cpp";
}

[[nodiscard]] path default_executable_path(const path &package_directory,
    const path &target_directory)
{
    std::error_code error;
    const auto absolute = std::filesystem::absolute(package_directory, error);
    const auto name = !error && !absolute.filename().empty() && absolute.filename() != "."
        ? absolute.filename()
        : std::filesystem::current_path(error).filename();
    return target_directory / name;
}

[[nodiscard]] std::optional<std::string> run_clang(std::vector<std::string> storage,
    const path &diagnostic_file, std::string_view phase)
{
    const auto clang = llvm::sys::findProgramByName("clang");
    if (!clang)
        return std::string("cannot find `clang` for ") + std::string(phase);
    storage.insert(storage.begin(), *clang);
    std::vector<llvm::StringRef> arguments;
    arguments.reserve(storage.size());
    for (const auto &argument : storage)
        arguments.emplace_back(argument);
    const auto diagnostic_path = diagnostic_file.string();
    std::vector<std::optional<llvm::StringRef>> redirects {
        std::nullopt,
        std::nullopt,
        llvm::StringRef(diagnostic_path),
    };
    const auto status = llvm::sys::ExecuteAndWait(*clang, arguments, std::nullopt,
        redirects);
    std::ifstream input(diagnostic_file);
    std::ostringstream message;
    message << input.rdbuf();
    auto detail = message.str();
    if (!detail.empty() && detail.back() == '\n')
        detail.pop_back();
    std::error_code remove_error;
    std::filesystem::remove(diagnostic_file, remove_error);
    if (status == 0)
        return std::nullopt;
    return std::string(phase) + " failed (exit status " + std::to_string(status) + ")"
        + (detail.empty() ? std::string { } : ": " + detail);
}

} // namespace

CompileResult Driver::compile(const CompileOptions &options) const
{
    CompileResult result;
    std::error_code ec;
    std::vector<SourceFile> parsed_files;
    std::vector<std::shared_ptr<const std::string>> source_texts;

    if (options.package_directory.empty()) {
        result.diagnostics.push_back(error("package directory is required"));
        return result;
    }

    if (!std::filesystem::exists(options.package_directory, ec) || ec) {
        result.diagnostics.push_back(error("package directory does not exist", options.package_directory));
        return result;
    }
    if (!std::filesystem::is_directory(options.package_directory, ec) || ec) {
        result.diagnostics.push_back(error("package path is not a directory", options.package_directory));
        return result;
    }

    auto files = source_files(options.package_directory, ec);
    if (ec) {
        result.diagnostics.push_back(error("cannot enumerate package directory: " + ec.message(),
            options.package_directory));
        return result;
    }
    if (files.empty()) {
        result.diagnostics.push_back(error("package contains no non-hidden .ryo source files",
            options.package_directory));
        return result;
    }

    for (const auto &file : files) {
        std::ifstream input(file);
        if (!input) {
            result.diagnostics.push_back(error("cannot read source file", file));
            continue;
        }

        std::ostringstream contents;
        contents << input.rdbuf();
        auto source_text = std::make_shared<const std::string>(contents.str());
        if (!has_package_main_header(contents.str())) {
            result.diagnostics.push_back(error("source file must begin with `package main`", file, 1, 1));
            continue;
        }

        const auto lexed = Lexer { }.lex(contents.str());
        for (const auto &diagnostic : lexed.diagnostics) {
            result.diagnostics.push_back(error(diagnostic.message, file, diagnostic.line,
                diagnostic.column));
        }
        if (!lexed.diagnostics.empty()) {
            continue;
        }

        auto parsed = parse(lexed.tokens);
        for (const auto &diagnostic : parsed.diagnostics) {
            result.diagnostics.push_back(error(diagnostic.message, file, diagnostic.line,
                diagnostic.column));
        }
        if (parsed.source.has_value()) {
            parsed.source->file_index = parsed_files.size();
            parsed_files.push_back(std::move(*parsed.source));
            source_texts.push_back(std::move(source_text));
        }
    }

    static constexpr std::string_view core_source = R"ryo(package main
type Result[T, E] enum {
    Ok(T)
    Err(E)
}

type AllocationError enum {
    Overflow
}

func checked_mul(a usize, b usize) Result[usize, ()] {
    if b == 0 {
        return Result[usize, ()].Ok(0)
    }
    if a > (~usize(0) / b) {
        return Result[usize, ()].Err(())
    }
    return Result[usize, ()].Ok(a * b)
}

func alloc[T](count usize) Result[[]T, AllocationError] uses [Alloc] {
    if count == 0 {
        return Result[[]T, AllocationError].Ok([]T(nil, 0))
    }
    element_size := sizeof(T)
    if element_size == 0 {
        return Result[[]T, AllocationError].Ok([]T(nil, count))
    }
    product := checked_mul(element_size, count)
    switch product {
    case Result.Ok(byte_count):
        pointer := Alloc.alloc(byte_count, alignof(T))
        return Result[[]T, AllocationError].Ok([]T(ptr_cast[*T](pointer), count))
    case Result.Err(discard):
        return Result[[]T, AllocationError].Err(AllocationError.Overflow)
    }
}

func free[T](items []T) uses [Alloc] {
    if items.len == 0 {
        return
    }
    if sizeof(T) == 0 {
        return
    }
    Alloc.free(ptr_cast[*u8](items.ptr))
}
)ryo";
    const auto core_lexed = Lexer { }.lex(core_source);
    auto core_parsed = core_lexed.diagnostics.empty()
        ? parse(core_lexed.tokens)
        : ParseResult { };
    if (!core_lexed.diagnostics.empty() || !core_parsed.source.has_value()) {
        std::string message = "invalid embedded core library source";
        if (!core_lexed.diagnostics.empty())
            message += ": " + core_lexed.diagnostics.front().message;
        else if (!core_parsed.diagnostics.empty()) {
            const auto &diagnostic = core_parsed.diagnostics.front();
            message += " at " + std::to_string(diagnostic.line) + ":"
                + std::to_string(diagnostic.column) + ": " + diagnostic.message;
            std::size_t line_begin = 0;
            for (std::size_t line = 1; line < diagnostic.line; ++line) {
                line_begin = core_source.find('\n', line_begin) + 1;
            }
            const auto line_end = core_source.find('\n', line_begin);
            message += " near `" + std::string(core_source.substr(line_begin, line_end == std::string_view::npos ? core_source.size() - line_begin : line_end - line_begin)) + "`";
        }
        result.diagnostics.push_back(error(std::move(message)));
        return result;
    }
    std::unordered_set<std::string> declared_names;
    for (const auto &file : parsed_files) {
        for (const auto &declaration : file.declarations) {
            if (const auto *type = std::get_if<TypeDecl>(&declaration.value))
                declared_names.insert(type->name);
            else if (const auto *effect = std::get_if<EffectDecl>(&declaration.value))
                declared_names.insert(effect->name);
            else if (const auto *function = std::get_if<FuncDecl>(&declaration.value);
                function != nullptr && !function->receiver.has_value())
                declared_names.insert(function->name);
        }
    }
    std::erase_if(core_parsed.source->declarations, [&](const TopDecl &declaration) {
        const auto name = std::visit([](const auto &value) { return value.name; },
            declaration.value);
        return declared_names.contains(name);
    });
    core_parsed.source->file_index = parsed_files.size();
    parsed_files.push_back(std::move(*core_parsed.source));
    files.push_back(options.package_directory / "<core>");
    source_texts.push_back(std::make_shared<const std::string>(core_source));

    if (!result.diagnostics.empty()) {
        return result;
    }

    const auto semantic = SemanticAnalyzer { parsed_files }.analyze();
    if (options.emit_hir)
        result.debug_output = dump_hir(semantic.hir_program);
    for (const auto &diagnostic : semantic.diagnostics) {
        const auto file = diagnostic.file_index < files.size()
            ? files[diagnostic.file_index]
            : options.package_directory;
        auto span = diagnostic.span;
        span.file_index = diagnostic.file_index;
        auto entry = error(diagnostic.message, file, 0, 0,
            diagnostic.file_index < source_texts.size() ? source_texts[diagnostic.file_index] : nullptr,
            span);
        set_source_location(entry);
        result.diagnostics.push_back(std::move(entry));
    }
    if (!result.diagnostics.empty()) {
        return result;
    }

    const auto hir_verification = verify_hir(semantic.hir_program);
    for (const auto &message : hir_verification.diagnostics) {
        result.diagnostics.push_back(error("HIR verification: " + message,
            options.package_directory));
    }
    if (!result.diagnostics.empty() || hir_verification.verified == nullptr)
        return result;

    auto mir = MirBuilder { }.lower(*hir_verification.verified);
    const auto wants_stage = [&](MirDumpStage stage) {
        if (!options.emit_mir_requested)
            return false;
        if (options.emit_mir.empty())
            return stage == MirDumpStage::Verified;
        return std::find(options.emit_mir.begin(), options.emit_mir.end(), stage)
            != options.emit_mir.end();
    };
    const auto emit_stage = [&](MirDumpStage stage) {
        if (wants_stage(stage))
            result.debug_output += dump_mir(mir, stage);
    };
    const auto error_stage = [&](MirDumpStage stage, std::optional<FunctionId> function = std::nullopt) {
        if (options.dump_on_error)
            result.error_dump += dump_mir(mir, stage, function);
    };
    emit_stage(MirDumpStage::Initial);
    const auto mir_verification = MirVerifier { }.verify(mir);
    for (const auto &diagnostic : mir_verification.diagnostics) {
        const auto file = diagnostic.span.file_index < files.size()
            ? files[diagnostic.span.file_index]
            : options.package_directory;
        result.diagnostics.push_back(error(diagnostic.message, file));
    }
    if (!result.diagnostics.empty()) {
        error_stage(MirDumpStage::Initial, mir_verification.diagnostics.empty() ? std::nullopt : std::optional<FunctionId> { mir_verification.diagnostics.front().function });
        return result;
    }

    for (const auto &diagnostic : collect_monomorphized_mir(mir)) {
        result.diagnostics.push_back(error(diagnostic, options.package_directory));
    }
    if (!result.diagnostics.empty())
        return result;

    analyze_mir_continuations(mir);

    const auto analyzed_verification = MirVerifier { }.verify(mir);
    for (const auto &diagnostic : analyzed_verification.diagnostics) {
        const auto file = diagnostic.span.file_index < files.size()
            ? files[diagnostic.span.file_index]
            : options.package_directory;
        result.diagnostics.push_back(error(diagnostic.message, file));
    }
    if (!result.diagnostics.empty()) {
        error_stage(MirDumpStage::Verified, analyzed_verification.diagnostics.empty() ? std::nullopt : std::optional<FunctionId> { analyzed_verification.diagnostics.front().function });
        return result;
    }

    emit_stage(MirDumpStage::Verified);

    auto backend = LlvmBackend { mir, options.target_triple, options.opt_level };
    const auto llvm = backend.lower();
    for (const auto &diagnostic : llvm.diagnostics) {
        result.diagnostics.push_back(error(diagnostic, options.package_directory));
    }
    if (!llvm.valid())
        return result;

    if (options.emit == EmitKind::LlvmIr) {
        if (options.output.empty()) {
            result.debug_output += llvm.module;
        } else {
            std::ofstream output(options.output);
            if (!output) {
                result.diagnostics.push_back(error("cannot write LLVM IR output", options.output));
                return result;
            }
            output << llvm.module;
        }
        result.success = true;
        return result;
    }

    const auto triple = selected_target(options);
    const auto current_directory = std::filesystem::current_path(ec);
    if (ec) {
        result.diagnostics.push_back(error("cannot determine current directory: " + ec.message()));
        return result;
    }
    const auto target_directory = current_directory / "target" / target_directory_name(triple)
        / ("O" + std::to_string(static_cast<int>(options.opt_level)));
    if (!std::filesystem::create_directories(target_directory, ec) && ec) {
        result.diagnostics.push_back(error("cannot create target directory: " + ec.message(),
            target_directory));
        return result;
    }
    const auto object_path = options.emit == EmitKind::Object && !options.output.empty()
        ? options.output
        : target_directory / "main.o";
    if (!object_path.parent_path().empty()
        && !std::filesystem::create_directories(object_path.parent_path(), ec) && ec) {
        result.diagnostics.push_back(error("cannot create object directory: " + ec.message(),
            object_path.parent_path()));
        return result;
    }
    std::optional<path> runtime;
    std::optional<path> runtime_source_path;
    if (options.emit == EmitKind::Executable) {
        runtime_source_path = runtime_source();
        if (!runtime_source_path.has_value()) {
            result.diagnostics.push_back(error("cannot locate the ryo executable for runtime source lookup"));
            return result;
        }
        if (!std::filesystem::exists(*runtime_source_path, ec) || ec) {
            result.diagnostics.push_back(error("runtime source does not exist: "
                    + runtime_source_path->string(),
                *runtime_source_path));
            return result;
        }
        runtime = target_directory / "runtime.o";
    }
    if (const auto diagnostic = backend.emit_object(object_path);
        diagnostic.has_value()) {
        result.diagnostics.push_back(error(*diagnostic, object_path));
        return result;
    }
    if (options.emit == EmitKind::Object) {
        result.output_path = object_path;
        result.success = true;
        return result;
    }
    std::vector<std::string> runtime_command {
        "--target=" + triple,
        "-x",
        "c++",
        "-std=c++23",
        "-O" + std::to_string(static_cast<int>(options.opt_level)),
        "-fno-exceptions",
        "-fno-rtti",
        "-c",
        runtime_source_path->string(),
        "-o",
        runtime->string(),
    };
    if (!options.sysroot.empty()) {
        runtime_command.insert(runtime_command.begin() + 1,
            "--sysroot=" + options.sysroot.string());
    }
    if (const auto diagnostic = run_clang(std::move(runtime_command),
            target_directory / "runtime.stderr", "runtime compilation");
        diagnostic.has_value()) {
        result.diagnostics.push_back(error(*diagnostic, *runtime));
        return result;
    }
    const auto output = options.output.empty()
        ? default_executable_path(options.package_directory, target_directory)
        : options.output;
    if (!output.parent_path().empty()
        && !std::filesystem::create_directories(output.parent_path(), ec) && ec) {
        result.diagnostics.push_back(error("cannot create executable directory: " + ec.message(),
            output.parent_path()));
        return result;
    }
    std::vector<std::string> link_command {
        "--target=" + triple,
        object_path.string(),
        runtime->string(),
        "-o",
        output.string(),
    };
    if (!options.sysroot.empty()) {
        link_command.insert(link_command.begin() + 1,
            "--sysroot=" + options.sysroot.string());
    }
    if (const auto diagnostic = run_clang(std::move(link_command),
            target_directory / "link.stderr", "linker");
        diagnostic.has_value()) {
        result.diagnostics.push_back(error(*diagnostic, output));
        return result;
    }
    result.output_path = output;
    result.success = true;
    return result;
}

} // namespace ryo::compiler
