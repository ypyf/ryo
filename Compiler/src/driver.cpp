#include <ryo/compiler/debug_dump.hpp>
#include <ryo/compiler/driver.hpp>
#include <ryo/compiler/ir.hpp>
#include <ryo/compiler/lexer.hpp>
#include <ryo/compiler/llvm_backend.hpp>
#include <ryo/compiler/parser.hpp>
#include <ryo/compiler/type_checker.hpp>

#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Program.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>

#include <algorithm>
#include <cctype>
#include <format>
#include <fstream>
#include <map>
#include <sstream>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ryo::compiler {
namespace {

using std::filesystem::path;

[[nodiscard]] std::string path_text(const path &value)
{
    const auto text = value.generic_u8string();
    return { reinterpret_cast<const char *>(text.data()), text.size() };
}

[[nodiscard]] bool valid_utf8(std::string_view text)
{
    for (std::size_t index = 0; index < text.size();) {
        const auto first = static_cast<unsigned char>(text[index]);
        if (first <= 0x7f) {
            ++index;
            continue;
        }
        const std::size_t length = first >= 0xc2 && first <= 0xdf ? 2
            : first >= 0xe0 && first <= 0xef                      ? 3
            : first >= 0xf0 && first <= 0xf4                      ? 4
                                                                  : 0;
        if (length == 0 || index + length > text.size())
            return false;
        for (std::size_t offset = 1; offset < length; ++offset) {
            const auto continuation = static_cast<unsigned char>(text[index + offset]);
            if (continuation < 0x80 || continuation > 0xbf)
                return false;
            if (offset == 1
                && ((first == 0xe0 && continuation < 0xa0) || (first == 0xed && continuation > 0x9f)
                    || (first == 0xf0 && continuation < 0x90)
                    || (first == 0xf4 && continuation > 0x8f)))
                return false;
        }
        index += length;
    }
    return true;
}

[[nodiscard]] std::string_view trim(std::string_view text)
{
    const auto whitespace = [](unsigned char character) {
        return character == ' ' || character == '\t' || character == '\r';
    };
    while (!text.empty() && whitespace(static_cast<unsigned char>(text.front())))
        text.remove_prefix(1);
    while (!text.empty() && whitespace(static_cast<unsigned char>(text.back())))
        text.remove_suffix(1);
    return text;
}

struct NativeDependency {
    std::string name;
    std::vector<path> sources;
    std::vector<path> objects;
    std::vector<path> library_files;
    std::vector<path> include_directories;
    std::vector<path> library_directories;
    std::vector<std::string> c_args;
    std::vector<std::string> link_args;
    std::vector<std::string> libraries;
    std::vector<std::string> frameworks;
    std::unordered_set<std::string> fields;
};

struct ProjectMetadata {
    std::string name;
    std::optional<std::string> version;
    std::vector<NativeDependency> native_dependencies;
};

[[nodiscard]] std::string_view strip_toml_comment(std::string_view line)
{
    bool quoted = false;
    bool escaped = false;
    for (std::size_t index = 0; index < line.size(); ++index) {
        const char character = line[index];
        if (escaped) {
            escaped = false;
            continue;
        }
        if (quoted && character == '\\') {
            escaped = true;
            continue;
        }
        if (character == '"') {
            quoted = !quoted;
            continue;
        }
        if (character == '#' && !quoted)
            return line.substr(0, index);
    }
    return line;
}

[[nodiscard]] std::optional<std::vector<std::string>> parse_toml_string_array(
    std::string_view value, std::string_view key, std::string &message)
{
    value = trim(value);
    if (value.size() < 2 || value.front() != '[' || value.back() != ']') {
        message = "`" + std::string(key) + "` in native dependency must be an array of strings";
        return std::nullopt;
    }
    value.remove_prefix(1);
    value.remove_suffix(1);
    std::vector<std::string> result;
    while (!trim(value).empty()) {
        value = trim(value);
        if (value.size() < 2 || value.front() != '"') {
            message = "`" + std::string(key) + "` in native dependency must contain strings";
            return std::nullopt;
        }
        value.remove_prefix(1);
        const auto quote = value.find('"');
        if (quote == std::string_view::npos
            || value.substr(0, quote).find('\\') != std::string_view::npos) {
            message = "`" + std::string(key) + "` in native dependency has an invalid string";
            return std::nullopt;
        }
        auto item = value.substr(0, quote);
        if (item.empty()) {
            message
                = "`" + std::string(key) + "` in native dependency cannot contain empty strings";
            return std::nullopt;
        }
        result.emplace_back(item);
        value.remove_prefix(quote + 1);
        value = trim(value);
        if (value.empty())
            break;
        if (value.front() != ',') {
            message = "`" + std::string(key) + "` in native dependency has an invalid array";
            return std::nullopt;
        }
        value.remove_prefix(1);
        value = trim(value);
        if (value.empty())
            break;
    }
    return result;
}

[[nodiscard]] std::optional<ProjectMetadata> parse_project_metadata(
    std::string_view contents, std::string &message)
{
    ProjectMetadata metadata;
    bool name_seen = false;
    bool version_seen = false;
    std::optional<std::size_t> active_native;
    bool root_table = true;
    std::unordered_set<std::string> native_names;
    std::size_t offset = 0;
    while (offset <= contents.size()) {
        const auto end = contents.find('\n', offset);
        auto line = trim(strip_toml_comment(contents.substr(
            offset, end == std::string_view::npos ? contents.size() - offset : end - offset)));
        if (!line.empty()) {
            if (line.front() == '[' && line.back() == ']') {
                const auto table = trim(line.substr(1, line.size() - 2));
                active_native.reset();
                root_table = false;
                if (table.starts_with("native.")) {
                    const auto name = table.substr(7);
                    if (name.empty() || name.find('.') != std::string_view::npos
                        || !std::ranges::all_of(name, [](unsigned char character) {
                               return std::isalnum(character) || character == '_'
                                   || character == '-';
                           })) {
                        message = "invalid native dependency table in ryo.toml";
                        return std::nullopt;
                    }
                    if (!native_names.emplace(name).second) {
                        message = "duplicate native dependency table `" + std::string(name) + "`";
                        return std::nullopt;
                    }
                    NativeDependency dependency;
                    dependency.name = name;
                    metadata.native_dependencies.push_back(std::move(dependency));
                    active_native = metadata.native_dependencies.size() - 1;
                }
            } else {
                const auto equals = line.find('=');
                if (equals != std::string_view::npos) {
                    const auto key = trim(line.substr(0, equals));
                    const auto value = trim(line.substr(equals + 1));
                    if (active_native) {
                        auto &dependency = metadata.native_dependencies[*active_native];
                        static const std::unordered_set<std::string_view> supported_fields {
                            "sources", "objects", "library_files", "include_dirs", "library_dirs",
                            "c_args", "link_args", "libraries", "frameworks"
                        };
                        if (!supported_fields.contains(key)) {
                            message = "unsupported field `" + std::string(key)
                                + "` in native dependency `" + dependency.name
                                + "`; specify sources, objects, library_files, include_dirs, "
                                  "library_dirs, "
                                  "c_args, link_args, libraries, or frameworks";
                            return std::nullopt;
                        }
                        if (!dependency.fields.emplace(key).second) {
                            message = "duplicate `" + std::string(key)
                                + "` field in native dependency `" + dependency.name + "`";
                            return std::nullopt;
                        }
                        const auto array = parse_toml_string_array(value, key, message);
                        if (!array)
                            return std::nullopt;
                        const auto paths = [&](std::vector<path> &target) {
                            for (const auto &item : *array)
                                target.emplace_back(item);
                        };
                        if (key == "sources")
                            paths(dependency.sources);
                        else if (key == "objects")
                            paths(dependency.objects);
                        else if (key == "library_files")
                            paths(dependency.library_files);
                        else if (key == "include_dirs")
                            paths(dependency.include_directories);
                        else if (key == "library_dirs")
                            paths(dependency.library_directories);
                        else if (key == "c_args")
                            dependency.c_args = *array;
                        else if (key == "link_args")
                            dependency.link_args = *array;
                        else if (key == "libraries")
                            dependency.libraries = *array;
                        else if (key == "frameworks")
                            dependency.frameworks = *array;
                    } else if (root_table && (key == "name" || key == "version")) {
                        const bool is_name = key == "name";
                        auto &seen = is_name ? name_seen : version_seen;
                        if (seen) {
                            message = "duplicate `" + std::string(key) + "` assignment in ryo.toml";
                            return std::nullopt;
                        }
                        seen = true;
                        if (value.size() < 2 || value.front() != '"' || value.back() != '"'
                            || value.find('\\') != std::string_view::npos) {
                            message = "`" + std::string(key)
                                + "` in ryo.toml must be a simple double-quoted string";
                            return std::nullopt;
                        }
                        auto parsed = std::string(value.substr(1, value.size() - 2));
                        if (is_name)
                            metadata.name = std::move(parsed);
                        else
                            metadata.version = std::move(parsed);
                    }
                }
            }
        }
        if (end == std::string_view::npos)
            break;
        offset = end + 1;
    }
    if (!name_seen || metadata.name.empty()) {
        message = "ryo.toml must define a non-empty `name` string";
        return std::nullopt;
    }
    return metadata;
}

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
    set_source_location(result);
    return result;
}

[[nodiscard]] bool is_source_file(const path &file)
{
    const auto name = path_text(file.filename());
    return !name.empty() && name.front() != '.' && path_text(file.extension()) == ".ryo";
}

[[nodiscard]] std::vector<path> source_files(const path &directory, std::error_code &ec)
{
    std::vector<path> files;
    for (const auto &entry : std::filesystem::directory_iterator(directory, ec)) {
        if (ec) {
            return { };
        }
        std::error_code status_error;
        const auto status = entry.symlink_status(status_error);
        if (!status_error && std::filesystem::is_regular_file(status)
            && is_source_file(entry.path())) {
            files.push_back(entry.path());
        }
    }
    std::ranges::sort(files, [](const path &left, const path &right) {
        return path_text(left.filename()) < path_text(right.filename());
    });
    return files;
}

[[nodiscard]] bool valid_module_component(std::string_view component)
{
    const auto is_ascii_letter = [](unsigned char character) {
        return (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z');
    };
    if (component.empty() || !(is_ascii_letter(component.front()) || component.front() == '_'))
        return false;
    if (!std::ranges::all_of(component, [&](unsigned char character) {
            return is_ascii_letter(character) || (character >= '0' && character <= '9')
                || character == '_';
        }))
        return false;
    return true;
}

[[nodiscard]] std::optional<std::string> validate_local_module_path(std::string_view value)
{
    if (value.empty() || value.front() == '/' || value.back() == '/'
        || value.find('\\') != std::string_view::npos || value.find(':') != std::string_view::npos)
        return std::nullopt;
    std::string normalized;
    std::size_t start = 0;
    while (start < value.size()) {
        const auto end = value.find('/', start);
        const auto component = value.substr(
            start, end == std::string_view::npos ? value.size() - start : end - start);
        if (!valid_module_component(component))
            return std::nullopt;
#ifdef _WIN32
        const auto upper = [&] {
            std::string value(component);
            std::ranges::transform(value, value.begin(),
                [](unsigned char character) { return static_cast<char>(std::toupper(character)); });
            return value;
        }();
        if (upper == "CON" || upper == "PRN" || upper == "AUX" || upper == "NUL"
            || (upper.size() == 4 && (upper.starts_with("COM") || upper.starts_with("LPT"))
                && upper.back() >= '1' && upper.back() <= '9'))
            return std::nullopt;
#endif
        if (!normalized.empty())
            normalized += '/';
        normalized += component;
        if (end == std::string_view::npos)
            break;
        start = end + 1;
    }
    return normalized;
}

[[nodiscard]] std::string selected_target(const CompileOptions &options)
{
    auto triple = options.target_triple.empty() ? llvm::sys::getDefaultTargetTriple()
                                                : options.target_triple;
    llvm::Triple target(triple);
    // Unversioned macOS triples use the bundled runtime's deployment baseline.
    if (target.isMacOSX() && (options.target_triple.empty() || target.getOSMajorVersion() == 0)) {
        target.setOSName("macosx15.0.0");
        triple = target.str();
    }
    return triple;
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

#ifdef __APPLE__
[[nodiscard]] std::optional<path> bundled_runtime(const llvm::Triple &target)
{
    if (!target.isMacOSX()
        || (target.getArch() != llvm::Triple::aarch64 && target.getArch() != llvm::Triple::x86_64))
        return std::nullopt;
    const auto executable
        = llvm::sys::fs::getMainExecutable("", reinterpret_cast<void *>(&bundled_runtime));
    if (executable.empty())
        return std::nullopt;
    const auto profile
        = target.getArch() == llvm::Triple::aarch64 ? "aarch64-apple-macos" : "x86_64-apple-macos";
    return path(executable).parent_path().parent_path() / "lib" / "runtime" / profile
        / "libryo_runtime.a";
}

#else
[[nodiscard]] std::optional<path> runtime_source()
{
    const auto executable
        = llvm::sys::fs::getMainExecutable("", reinterpret_cast<void *>(&runtime_source));
    if (executable.empty())
        return std::nullopt;
    return path(executable).parent_path().parent_path() / "share" / "runtime" / "ryo_runtime.cpp";
}

#endif

[[nodiscard]] std::optional<path> standard_library_directory()
{
    const auto executable = llvm::sys::fs::getMainExecutable(
        "", reinterpret_cast<void *>(&standard_library_directory));
    if (executable.empty())
        return std::nullopt;
    return path(executable).parent_path().parent_path() / "share" / "std";
}

[[nodiscard]] std::string executable_name(std::string name, const path &project_directory)
{
    for (auto &character : name) {
        if (!(std::isalnum(static_cast<unsigned char>(character)) || character == '-'
                || character == '_' || character == '.')) {
            character = '_';
        }
    }
    if (!name.empty() && name != "." && name != "..")
        return name;

    std::error_code error;
    const auto absolute = std::filesystem::absolute(project_directory, error);
    const auto fallback = !error && !absolute.filename().empty() && absolute.filename() != "."
        ? absolute.filename()
        : std::filesystem::current_path(error).filename();
    return fallback.string();
}

[[nodiscard]] path default_executable_path(
    const path &project_directory, const path &target_directory, std::string project_name)
{
    return target_directory / executable_name(std::move(project_name), project_directory);
}

[[nodiscard]] std::optional<std::string> build_identity(const path &mode_directory)
{
    std::ifstream input(mode_directory / ".ryo-build");
    if (!input)
        return std::nullopt;
    std::string root;
    std::string name;
    if (!std::getline(input, root) || !std::getline(input, name))
        return std::nullopt;
    return root + "\n" + name;
}

[[nodiscard]] bool reserve_build_identity(const path &mode_directory, const path &project_root,
    std::string_view project_name, std::string &message)
{
    const auto identity = project_root.generic_string() + "\n" + std::string(project_name);
    if (const auto existing = build_identity(mode_directory); existing && *existing != identity) {
        message = "build directory belongs to another project: " + mode_directory.string();
        return false;
    }
    std::ofstream output(mode_directory / ".ryo-build", std::ios::trunc);
    if (!output) {
        message
            = "cannot write build directory metadata: " + (mode_directory / ".ryo-build").string();
        return false;
    }
    output << identity;
    return true;
}

[[nodiscard]] std::optional<std::string> run_tool(std::string_view name,
    std::vector<std::string> storage, const path &diagnostic_file, std::string_view phase,
    std::string *output = nullptr)
{
    const auto program = llvm::sys::findProgramByName(name);
    if (!program)
        return std::format("cannot find `{}` for {}", name, phase);
    storage.insert(storage.begin(), *program);
    std::vector<llvm::StringRef> arguments;
    arguments.reserve(storage.size());
    for (const auto &argument : storage)
        arguments.emplace_back(argument);
    const auto diagnostic_path = diagnostic_file.string();
    const auto output_path = diagnostic_path + ".stdout";
    std::vector<std::optional<llvm::StringRef>> redirects {
        std::nullopt,
        output ? std::optional<llvm::StringRef>(output_path) : std::nullopt,
        llvm::StringRef(diagnostic_path),
    };
    const auto status = llvm::sys::ExecuteAndWait(*program, arguments, std::nullopt, redirects);
    if (output) {
        std::ifstream input(output_path);
        std::ostringstream stream;
        stream << input.rdbuf();
        *output = stream.str();
        while (!output->empty() && (output->back() == '\n' || output->back() == '\r'))
            output->pop_back();
        std::error_code remove_error;
        std::filesystem::remove(output_path, remove_error);
    }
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

[[nodiscard]] std::optional<std::string> run_clang(
    std::vector<std::string> storage, const path &diagnostic_file, std::string_view phase)
{
    return run_tool("clang", std::move(storage), diagnostic_file, phase);
}

#ifdef __APPLE__
[[nodiscard]] std::optional<std::string> link_macos(const llvm::Triple &target, const path &object,
    const path &runtime, const path &output, const path &directory)
{
    const auto diagnostic_file = directory / "link.stderr";
    std::string sdk;
    if (const auto diagnostic = run_tool("/usr/bin/xcrun", { "--sdk", "macosx", "--show-sdk-path" },
            diagnostic_file, "macOS SDK discovery", &sdk))
        return diagnostic;
    std::string sdk_version;
    if (const auto diagnostic
        = run_tool("/usr/bin/xcrun", { "--sdk", "macosx", "--show-sdk-version" }, diagnostic_file,
            "macOS SDK version discovery", &sdk_version))
        return diagnostic;
    if (sdk.empty() || sdk_version.empty())
        return "macOS SDK discovery returned an empty SDK path or version";
    llvm::VersionTuple minimum;
    target.getMacOSXVersion(minimum);
    if (minimum < llvm::VersionTuple(15, 0))
        minimum = llvm::VersionTuple(15, 0);
    return run_tool("/usr/bin/xcrun",
        { "--sdk", "macosx", "ld", "-arch",
            target.getArch() == llvm::Triple::aarch64 ? "arm64" : "x86_64", "-platform_version",
            "macos", minimum.getAsString(), sdk_version, "-syslibroot", sdk, object.string(),
            runtime.string(), "-lSystem", "-o", output.string() },
        diagnostic_file, "macOS linker (requires Xcode or Command Line Tools)");
}
#endif

[[nodiscard]] TypeExpr generated_named_type(std::string name, SourceSpan span)
{
    TypeExpr type;
    type.name = std::move(name);
    type.span = span;
    return type;
}

[[nodiscard]] TypeExpr generated_test_failure_effect(SourceSpan span, std::string qualifier)
{
    auto failure = generated_named_type("Failure", span);
    failure.qualifier = std::move(qualifier);
    TypeExpr unit;
    unit.kind = TypeExpr::Kind::Tuple;
    unit.span = span;
    GenericArgumentSyntax argument;
    argument.type = std::make_shared<TypeExpr>(std::move(unit));
    argument.span = span;
    failure.generic_arguments.push_back(std::move(argument));
    return failure;
}

[[nodiscard]] ExprPtr generated_boolean(bool value, SourceSpan span)
{
    auto expression = std::make_shared<Expr>();
    expression->kind = Expr::Kind::Boolean;
    expression->value = value ? "true" : "false";
    expression->span = span;
    return expression;
}

void lower_test_declarations(std::vector<SourceFile> &sources, const std::vector<path> &files,
    const std::vector<std::shared_ptr<const std::string>> &source_texts)
{
    std::size_t test_index = 0;
    for (std::size_t file_index = 0; file_index < sources.size(); ++file_index) {
        auto &source = sources[file_index];
        if (source.tests.empty())
            continue;
        const auto effects_import
            = std::ranges::find_if(source.imports, [](const ImportDecl &import) {
                  return import.kind == ImportDecl::Kind::Module && import.path == "std/effects";
              });
        const auto effects_alias = effects_import->module_alias.value_or("effects");
        for (auto &test : source.tests) {
            std::error_code path_error;
            const auto current_directory = std::filesystem::current_path(path_error);
            auto display_path = path_error
                ? files[file_index]
                : files[file_index].lexically_relative(current_directory);
            if (display_path.empty())
                display_path = files[file_index];
            auto display_name = path_text(display_path);
            std::size_t line = 1;
            if (file_index < source_texts.size()) {
                const auto &text = *source_texts[file_index];
                const auto limit = std::min(test.span.begin_offset, text.size());
                line += static_cast<std::size_t>(std::count(
                    text.begin(), text.begin() + static_cast<std::ptrdiff_t>(limit), '\n'));
            }
            display_name += ":" + std::to_string(line);
            if (test.name.has_value() && !test.name->empty())
                display_name += " " + *test.name;

            FuncDecl body_function;
            body_function.is_private = true;
            body_function.role = FunctionRole::TestBody;
            body_function.name = "__ryo_test_body_" + std::to_string(test_index);
            body_function.body = std::move(test.body);
            body_function.uses
                = std::vector<TypeExpr> { generated_test_failure_effect(test.span, effects_alias) };
            body_function.span = test.span;
            auto body_call = std::make_shared<Expr>();
            body_call->kind = Expr::Kind::Call;
            body_call->span = test.span;
            auto body_name = std::make_shared<Expr>();
            body_name->kind = Expr::Kind::Name;
            body_name->value = body_function.name;
            body_name->span = test.span;
            body_call->children.push_back(std::move(body_name));
            source.declarations.push_back(TopDecl { std::move(body_function) });

            FuncDecl completion_function;
            completion_function.is_private = true;
            completion_function.role = FunctionRole::TestBody;
            completion_function.name = "__ryo_test_run_" + std::to_string(test_index);
            completion_function.return_type = generated_named_type("bool", test.span);
            completion_function.uses
                = std::vector<TypeExpr> { generated_test_failure_effect(test.span, effects_alias) };
            completion_function.span = test.span;
            auto invoke_body = std::make_shared<Stmt>();
            invoke_body->kind = Stmt::Kind::Expression;
            invoke_body->expression = std::move(body_call);
            invoke_body->span = test.span;
            completion_function.body.push_back(std::move(invoke_body));
            auto success = std::make_shared<Stmt>();
            success->kind = Stmt::Kind::Return;
            success->expression = generated_boolean(true, test.span);
            success->span = test.span;
            completion_function.body.push_back(std::move(success));

            auto completion_call = std::make_shared<Expr>();
            completion_call->kind = Expr::Kind::Call;
            completion_call->span = test.span;
            auto completion_name = std::make_shared<Expr>();
            completion_name->kind = Expr::Kind::Name;
            completion_name->value = completion_function.name;
            completion_name->span = test.span;
            completion_call->children.push_back(std::move(completion_name));
            source.declarations.push_back(TopDecl { std::move(completion_function) });

            auto caught = std::make_shared<Expr>();
            caught->kind = Expr::Kind::Catch;
            caught->span = test.span;
            caught->children.push_back(std::move(completion_call));
            auto failure_clause = std::make_shared<CatchClause>();
            failure_clause->wildcard = true;
            failure_clause->value = generated_boolean(false, test.span);
            failure_clause->span = test.span;
            caught->catch_clauses.push_back(std::move(failure_clause));

            FuncDecl test_function;
            test_function.is_private = true;
            test_function.name = "__ryo_test_entry_" + std::to_string(test_index);
            test_function.return_type = generated_named_type("bool", test.span);
            test_function.role = FunctionRole::TestEntry;
            test_function.test_origin = TestOrigin { std::move(display_name) };
            test_function.span = test.span;
            auto test_return = std::make_shared<Stmt>();
            test_return->kind = Stmt::Kind::Return;
            test_return->expression = std::move(caught);
            test_return->span = test.span;
            test_function.body.push_back(std::move(test_return));
            source.declarations.push_back(TopDecl { std::move(test_function) });
            ++test_index;
        }
        source.tests.clear();
    }
}

} // namespace

CompileResult Driver::compile(const CompileOptions &options)
{
    CompileResult result;
    std::error_code ec;
    std::vector<path> files;
    std::vector<SourceFile> parsed_files;
    std::vector<std::shared_ptr<const std::string>> source_texts;

    if (options.project_directory.empty()) {
        result.diagnostics.push_back(error("cannot determine project directory"));
        return result;
    }

    const auto root = std::filesystem::canonical(options.project_directory, ec);
    if (ec) {
        result.diagnostics.push_back(
            error("project directory does not exist", options.project_directory));
        return result;
    }
    if (!std::filesystem::is_directory(root, ec) || ec) {
        result.diagnostics.push_back(
            error("project path is not a directory", options.project_directory));
        return result;
    }
    const auto metadata_path = root / "ryo.toml";
    const auto has_metadata = std::filesystem::exists(metadata_path, ec);
    if (ec) {
        result.diagnostics.push_back(
            error("cannot inspect project metadata: " + ec.message(), metadata_path));
        return result;
    }
    ProjectMetadata project_metadata;
    if (has_metadata) {
        std::ifstream metadata_input(metadata_path, std::ios::binary);
        if (!metadata_input) {
            result.diagnostics.push_back(error("cannot read project metadata", metadata_path));
            return result;
        }
        std::ostringstream metadata_contents;
        metadata_contents << metadata_input.rdbuf();
        std::string metadata_message;
        auto parsed_metadata = parse_project_metadata(metadata_contents.str(), metadata_message);
        if (!parsed_metadata) {
            result.diagnostics.push_back(error(std::move(metadata_message), metadata_path));
            return result;
        }
        project_metadata = std::move(*parsed_metadata);
    }
    ModuleBindings module_bindings;
    std::map<std::string, path> module_directories { { "", root } };
    std::map<std::string, std::vector<std::string>> module_edges;
    std::unordered_set<std::string> scanned_modules;
    const auto standard_library = standard_library_directory();
    while (true) {
        const auto module = std::find_if(module_directories.begin(), module_directories.end(),
            [&](const auto &entry) { return !scanned_modules.contains(entry.first); });
        if (module == module_directories.end())
            break;
        const auto module_key = module->first;
        scanned_modules.insert(module_key);
        auto module_files = source_files(module->second, ec);
        if (ec) {
            result.diagnostics.push_back(
                error("cannot enumerate module directory: " + ec.message(), module->second));
            continue;
        }
        if (module_files.empty()) {
            result.diagnostics.push_back(error(module_key.empty()
                    ? "root module contains no non-hidden .ryo source files"
                    : "imported module contains no non-hidden .ryo source files",
                module->second));
            continue;
        }
        std::vector<std::pair<SourceFile, std::shared_ptr<const std::string>>> parsed_module_files;
        for (const auto &file : module_files) {
            if (!valid_utf8(path_text(file.filename()))) {
                result.diagnostics.push_back(error("source filename is not valid UTF-8", file));
                continue;
            }
            std::ifstream input(file, std::ios::binary);
            if (!input) {
                result.diagnostics.push_back(error("cannot read source file", file));
                continue;
            }
            std::ostringstream contents;
            contents << input.rdbuf();
            auto source_text = std::make_shared<const std::string>(contents.str());
            const auto lexed = Lexer::lex(contents.str());
            for (const auto &diagnostic : lexed.diagnostics)
                result.diagnostics.push_back(attach_source(diagnostic, file, source_text));
            if (!lexed.diagnostics.empty())
                continue;
            auto parsed = parse(lexed.tokens);
            for (const auto &diagnostic : parsed.diagnostics)
                result.diagnostics.push_back(attach_source(diagnostic, file, source_text));
            if (!parsed.source.has_value())
                continue;
            parsed.source->module_path = module_key;
            parsed.source->is_root_module = module_key.empty();
            files.push_back(file);
            if (options.test_mode && !parsed.source->tests.empty() && module_key != "std/testing"
                && std::ranges::none_of(parsed.source->imports, [](const ImportDecl &import) {
                       return import.kind == ImportDecl::Kind::Module
                           && import.path == "std/testing";
                   })) {
                ImportDecl testing_import;
                testing_import.path = "std/testing";
                testing_import.module_alias = "__RyoTesting";
                testing_import.span = parsed.source->tests.front().span;
                parsed.source->imports.push_back(std::move(testing_import));
            }
            if (options.test_mode && !parsed.source->tests.empty() && module_key != "std/effects"
                && std::ranges::none_of(parsed.source->imports, [](const ImportDecl &import) {
                       return import.kind == ImportDecl::Kind::Module
                           && import.path == "std/effects";
                   })) {
                ImportDecl effects_import;
                effects_import.path = "std/effects";
                effects_import.module_alias = "__RyoEffects";
                effects_import.span = parsed.source->tests.front().span;
                parsed.source->imports.push_back(std::move(effects_import));
            }

            for (auto &import : parsed.source->imports) {
                if (import.path == "std" || import.path.starts_with("std/")) {
                    const auto normalized = validate_local_module_path(import.path);
                    if (!standard_library.has_value() || !normalized.has_value()
                        || *normalized == "std") {
                        result.diagnostics.push_back(
                            error("standard library module is not provided by this toolchain: `"
                                    + import.path + "`",
                                file, 0, 0, source_text, import.span));
                        continue;
                    }
                    std::error_code standard_ec;
                    const auto standard_root
                        = std::filesystem::canonical(*standard_library, standard_ec);
                    auto target = *standard_library / path(normalized->substr(4));
                    bool invalid_entry = static_cast<bool>(standard_ec);
                    auto current = *standard_library;
                    for (const auto &component : path(normalized->substr(4))) {
                        current /= component;
                        const auto status = std::filesystem::symlink_status(current, standard_ec);
                        if (standard_ec || std::filesystem::is_symlink(status)
                            || !std::filesystem::is_directory(status)) {
                            invalid_entry = true;
                            break;
                        }
                    }
                    const auto resolved = invalid_entry
                        ? path { }
                        : std::filesystem::canonical(target, standard_ec);
                    if (invalid_entry || standard_ec
                        || std::mismatch(standard_root.begin(), standard_root.end(),
                               resolved.begin(), resolved.end())
                                .first
                            != standard_root.end()) {
                        result.diagnostics.push_back(
                            error("standard library module is not provided by this toolchain: `"
                                    + import.path + "`",
                                file, 0, 0, source_text, import.span));
                        continue;
                    }
                    const auto &actual_key = *normalized;
                    module_bindings.emplace(&import, actual_key);
                    module_edges[module_key].push_back(actual_key);
                    const auto [found, inserted] = module_directories.emplace(actual_key, resolved);
                    if (!inserted && found->second != resolved)
                        result.diagnostics.push_back(error("module path resolves inconsistently",
                            file, 0, 0, source_text, import.span));
                    continue;
                }
                const auto normalized = validate_local_module_path(import.path);
                if (!normalized.has_value()) {
                    result.diagnostics.push_back(
                        error("invalid module import path `" + import.path + "`", file, 0, 0,
                            source_text, import.span));
                    continue;
                }
                const auto &target_key = *normalized;
                auto target = root / path(target_key);
                auto current = root;
                bool invalid_entry = false;
                for (const auto &component : path(target_key)) {
                    current /= component;
                    const auto status = std::filesystem::symlink_status(current, ec);
                    if (ec || std::filesystem::is_symlink(status)
                        || !std::filesystem::is_directory(status)) {
                        invalid_entry = true;
                        break;
                    }
                }
                if (invalid_entry || !std::filesystem::is_directory(target, ec) || ec) {
                    result.diagnostics.push_back(
                        error("module path is not a safe directory beneath the root: `" + target_key
                                + "`",
                            file, 0, 0, source_text, import.span));
                    ec.clear();
                    continue;
                }
                const auto resolved = std::filesystem::canonical(target, ec);
                if (ec
                    || std::mismatch(root.begin(), root.end(), resolved.begin(), resolved.end())
                            .first
                        != root.end()) {
                    result.diagnostics.push_back(
                        error("module path escapes the root module directory", file, 0, 0,
                            source_text, import.span));
                    ec.clear();
                    continue;
                }
                const auto actual_key = resolved.lexically_relative(root).generic_string();
                module_bindings.emplace(&import, actual_key);
                module_edges[module_key].push_back(actual_key);
                const auto [found, inserted] = module_directories.emplace(actual_key, resolved);
                if (!inserted && found->second != resolved) {
                    result.diagnostics.push_back(error("module path resolves inconsistently", file,
                        0, 0, source_text, import.span));
                }
            }
            parsed_module_files.emplace_back(std::move(*parsed.source), std::move(source_text));
        }
        for (auto &[source, text] : parsed_module_files) {
            source.file_index = parsed_files.size();
            parsed_files.push_back(std::move(source));
            source_texts.push_back(std::move(text));
        }
    }
    if (!result.diagnostics.empty())
        return result;

    for (auto &[module, edges] : module_edges) {
        static_cast<void>(module);
        std::ranges::sort(edges);
        edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
    }
    std::unordered_map<std::string, int> indices;
    std::unordered_map<std::string, int> lowlinks;
    std::unordered_set<std::string> on_stack;
    std::vector<std::string> stack;
    std::vector<std::vector<std::string>> components;
    int next_index = 0;
    const auto visit = [&](const std::string &node, const auto &self) -> void {
        indices[node] = next_index;
        lowlinks[node] = next_index++;
        stack.push_back(node);
        on_stack.insert(node);
        for (const auto &target : module_edges[node]) {
            if (!indices.contains(target)) {
                self(target, self);
                lowlinks[node] = std::min(lowlinks[node], lowlinks[target]);
            } else if (on_stack.contains(target)) {
                lowlinks[node] = std::min(lowlinks[node], indices[target]);
            }
        }
        if (lowlinks[node] != indices[node])
            return;
        std::vector<std::string> component;
        while (!stack.empty()) {
            auto member = std::move(stack.back());
            stack.pop_back();
            on_stack.erase(member);
            component.push_back(member);
            if (member == node)
                break;
        }
        std::ranges::sort(component);
        components.push_back(std::move(component));
    };
    for (const auto &[module, directory] : module_directories) {
        static_cast<void>(directory);
        if (!indices.contains(module))
            visit(module, visit);
    }
    std::ranges::sort(components,
        [](const auto &left, const auto &right) { return left.front() < right.front(); });
    for (const auto &component : components) {
        const std::unordered_set<std::string> members(component.begin(), component.end());
        const auto &start = component.front();
        const bool cyclic = component.size() > 1
            || std::ranges::find(module_edges[start], start) != module_edges[start].end();
        if (!cyclic)
            continue;
        std::vector<std::string> best;
        for (const auto &first : module_edges[start]) {
            if (!members.contains(first))
                continue;
            std::vector<std::vector<std::string>> pending { { start, first } };
            std::unordered_set<std::string> seen { start, first };
            bool found_cycle = false;
            while (!pending.empty() && !found_cycle) {
                auto path = std::move(pending.front());
                pending.erase(pending.begin());
                const auto &last = path.back();
                if (last == start) {
                    if (best.empty() || path.size() < best.size()
                        || (path.size() == best.size() && path < best))
                        best = std::move(path);
                    found_cycle = true;
                    break;
                }
                for (const auto &next : module_edges[last]) {
                    if (!members.contains(next))
                        continue;
                    if (next != start && !seen.insert(next).second)
                        continue;
                    auto extended = path;
                    extended.push_back(next);
                    pending.push_back(std::move(extended));
                }
            }
        }
        std::string chain;
        for (const auto &module : best) {
            if (!chain.empty())
                chain += " -> ";
            chain += module.empty() ? "main" : module;
        }
        result.diagnostics.push_back(error("module import cycle: " + chain));
    }
    if (!result.diagnostics.empty())
        return result;

    if (options.test_mode)
        lower_test_declarations(parsed_files, files, source_texts);

    const auto located_diagnostic = [&](const DiagnosticRecord &record) {
        return locate_diagnostic(record, files, source_texts, root);
    };
    const auto triple = selected_target(options);
    const llvm::Triple c_target(triple);
    const auto semantic = TypeChecker { parsed_files, std::move(module_bindings), options.test_mode,
        c_target.isOSWindows(), c_target.isAArch64() && c_target.isOSLinux(),
        options.constant_limits }
                              .check(options.check_unsafe);
    if (options.emit_hir)
        result.debug_output = dump_hir(semantic.hir_program);
    for (const auto &diagnostic : semantic.diagnostics) {
        result.diagnostics.push_back(located_diagnostic(diagnostic));
    }
    if (!result.diagnostics.empty()) {
        return result;
    }

    const auto hir_verification = verify_hir(semantic.hir_program);
    for (const auto &message : hir_verification.diagnostics) {
        auto diagnostic = attach_source(message, root, nullptr);
        diagnostic.message = "HIR verification: " + diagnostic.message;
        result.diagnostics.push_back(std::move(diagnostic));
    }
    if (!result.diagnostics.empty() || hir_verification.verified == nullptr)
        return result;

    auto mir = MirBuilder::lower(*hir_verification.verified);
    if (options.test_mode) {
        const auto base = std::filesystem::current_path(ec);
        if (ec) {
            result.diagnostics.push_back(
                error("cannot determine current directory: " + ec.message()));
            return result;
        }
        for (auto &function : mir.functions)
            for (auto &block : function.blocks)
                for (auto &instruction : block.instructions) {
                    if (instruction.opcode != MirOpcode::Call
                        && instruction.opcode != MirOpcode::Perform)
                        continue;
                    const auto &span = instruction.span;
                    if (span.file_index >= files.size())
                        continue;
                    Diagnostic location;
                    location.source = source_texts[span.file_index];
                    location.span = span;
                    set_source_location(location);
                    auto relative = files[span.file_index].lexically_relative(base);
                    if (relative.empty())
                        relative = files[span.file_index];
                    instruction.source_location = path_text(relative) + ":"
                        + std::to_string(location.line) + ":" + std::to_string(location.column);
                }
    }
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
    const auto error_stage
        = [&](std::string_view phase, std::optional<FunctionId> function = std::nullopt) {
              if (options.dump_on_error)
                  result.error_dump += dump_mir(mir, MirDumpStage::Initial, function, phase);
          };
    emit_stage(MirDumpStage::Initial);
    const auto mir_verification = MirVerifier::verify(mir);
    for (const auto &diagnostic : mir_verification.diagnostics) {
        result.diagnostics.push_back(located_diagnostic(diagnostic));
    }
    if (!result.diagnostics.empty()) {
        error_stage("generic-verification",
            mir_verification.diagnostics.empty()
                ? std::nullopt
                : std::optional<FunctionId> { mir_verification.diagnostics.front().function });
        return result;
    }

    for (const auto &diagnostic : verify_one_shot_continuations(mir).diagnostics)
        result.diagnostics.push_back(located_diagnostic(diagnostic));
    if (!result.diagnostics.empty()) {
        error_stage("one-shot-continuations");
        return result;
    }

    for (const auto &diagnostic : collect_monomorphized_mir(mir)) {
        result.diagnostics.push_back(located_diagnostic(diagnostic));
    }
    if (!result.diagnostics.empty()) {
        error_stage("instance-collection");
        return result;
    }

    const auto concrete_verification = MirVerifier::verify(mir);
    for (const auto &diagnostic : concrete_verification.diagnostics) {
        result.diagnostics.push_back(located_diagnostic(diagnostic));
    }
    const auto concrete_analysis = verify_mir_analysis(mir, true);
    for (const auto &diagnostic : concrete_analysis.diagnostics)
        result.diagnostics.push_back(located_diagnostic(diagnostic));
    if (!result.diagnostics.empty()) {
        error_stage("concrete-verification");
        return result;
    }

    simplify_mir_effects(mir);
    const auto simplified = MirVerifier::verify(mir);
    for (const auto &diagnostic : simplified.diagnostics)
        result.diagnostics.push_back(located_diagnostic(diagnostic));
    if (!result.diagnostics.empty()) {
        error_stage("effect-simplification");
        return result;
    }

    analyze_mir_continuations(mir);

    const auto prepared_analysis = verify_mir_analysis(mir, true, true);
    for (const auto &diagnostic : prepared_analysis.diagnostics)
        result.diagnostics.push_back(located_diagnostic(diagnostic));
    const auto analyzed_verification = MirVerifier::verify(mir);
    for (const auto &diagnostic : analyzed_verification.diagnostics) {
        result.diagnostics.push_back(located_diagnostic(diagnostic));
    }
    if (!result.diagnostics.empty()) {
        error_stage("continuation-verification",
            analyzed_verification.diagnostics.empty()
                ? std::nullopt
                : std::optional<FunctionId> { analyzed_verification.diagnostics.front().function });
        return result;
    }

    emit_stage(MirDumpStage::Verified);

    auto backend = LlvmBackend { mir, triple, options.opt_level, options.check_unsafe };
    const auto llvm = backend.lower();
    for (const auto &diagnostic : llvm.diagnostics) {
        result.diagnostics.push_back(attach_source(diagnostic, root, nullptr));
    }
    if (!llvm.valid()) {
        error_stage("llvm-lowering");
        return result;
    }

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

    const auto target_root = options.target_directory.empty()
        ? root / "target"
        : (options.target_directory.is_absolute() ? options.target_directory
                                                  : root / options.target_directory);
    const auto mode_directory
        = target_root / (options.build_mode == BuildMode::Debug ? "debug" : "release");
    if (!std::filesystem::create_directories(mode_directory, ec) && ec) {
        result.diagnostics.push_back(
            error("cannot create build directory: " + ec.message(), mode_directory));
        return result;
    }
    if (options.target_directory.empty()) {
        std::string build_message;
        if (!reserve_build_identity(mode_directory, root, project_metadata.name, build_message)) {
            result.diagnostics.push_back(error(std::move(build_message), mode_directory));
            return result;
        }
    }
    const auto target_directory = mode_directory / target_directory_name(triple)
        / ("O" + std::to_string(static_cast<int>(options.opt_level)));
    if (!std::filesystem::create_directories(target_directory, ec) && ec) {
        result.diagnostics.push_back(
            error("cannot create target directory: " + ec.message(), target_directory));
        return result;
    }
    const auto object_path = options.emit == EmitKind::Object && !options.output.empty()
        ? options.output
        : target_directory / "main.o";
    if (!object_path.parent_path().empty()
        && !std::filesystem::create_directories(object_path.parent_path(), ec) && ec) {
        result.diagnostics.push_back(
            error("cannot create object directory: " + ec.message(), object_path.parent_path()));
        return result;
    }
    std::optional<path> runtime;
    std::optional<path> runtime_source_path;
    if (options.emit == EmitKind::Executable) {
        if (!options.runtime_library.empty()) {
            runtime = options.runtime_library;
        } else {
#ifdef __APPLE__
            const auto bundled = bundled_runtime(c_target);
            if (!bundled) {
                result.diagnostics.push_back(
                    error(std::format("no bundled runtime for target `{}`. "
                                      "provide --runtime-library and an external target toolchain",
                        triple)));
                return result;
            }
            llvm::VersionTuple minimum;
            c_target.getMacOSXVersion(minimum);
            if (minimum < llvm::VersionTuple(15, 0)) {
                result.diagnostics.push_back(error("bundled runtime requires macOS 15 or later"));
                return result;
            }
            runtime = bundled;
#else
            runtime_source_path = runtime_source();
            if (!runtime_source_path.has_value()) {
                result.diagnostics.push_back(error("cannot locate the ryo runtime source"));
                return result;
            }
            runtime = target_directory / "runtime.o";
#endif
        }
        const auto &required = runtime_source_path ? *runtime_source_path : *runtime;
        if (!std::filesystem::exists(required, ec) || ec) {
            result.diagnostics.push_back(
                error(runtime_source_path ? "runtime source does not exist: " + required.string()
                                          : "runtime library does not exist: " + required.string(),
                    required));
            return result;
        }
    }
    if (const auto diagnostic = backend.emit_object(object_path); diagnostic.has_value()) {
        result.diagnostics.push_back(error(*diagnostic, object_path));
        return result;
    }
    if (options.emit == EmitKind::Object) {
        result.output_path = object_path;
        result.success = true;
        return result;
    }
    std::vector<std::string> target_arguments { "--target=" + triple };
    if (!options.sysroot.empty())
        target_arguments.push_back("--sysroot=" + options.sysroot.string());
    if (runtime_source_path) {
        auto runtime_command = target_arguments;
        runtime_command.insert(runtime_command.end(),
            {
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
            });
        if (const auto diagnostic = run_clang(std::move(runtime_command),
                target_directory / "runtime.stderr", "runtime compilation");
            diagnostic.has_value()) {
            result.diagnostics.push_back(error(*diagnostic, *runtime));
            return result;
        }
    }
    const auto output = options.output.empty()
        ? default_executable_path(root, mode_directory, project_metadata.name)
        : options.output;
    if (!output.parent_path().empty()
        && !std::filesystem::create_directories(output.parent_path(), ec) && ec) {
        result.diagnostics.push_back(
            error("cannot create executable directory: " + ec.message(), output.parent_path()));
        return result;
    }
    auto link_command = target_arguments;
    link_command.insert(link_command.end(),
        {
            object_path.string(),
            "-o",
            output.string(),
        });
    std::vector<path> configured_sources;
    std::vector<path> configured_objects;
    std::vector<path> configured_library_files;
    std::vector<path> configured_include_directories;
    std::vector<path> configured_library_directories;
    std::vector<std::string> configured_c_args;
    std::vector<std::string> configured_link_args;
    std::vector<std::string> configured_libraries;
    std::vector<std::string> configured_frameworks;
    const auto project_path
        = [&](const path &value) { return value.is_absolute() ? value : root / value; };
    for (const auto &dependency : project_metadata.native_dependencies) {
        for (const auto &source : dependency.sources)
            configured_sources.push_back(project_path(source));
        for (const auto &object : dependency.objects)
            configured_objects.push_back(project_path(object));
        for (const auto &library_file : dependency.library_files)
            configured_library_files.push_back(project_path(library_file));
        for (const auto &directory : dependency.include_directories)
            configured_include_directories.push_back(project_path(directory));
        for (const auto &directory : dependency.library_directories)
            configured_library_directories.push_back(project_path(directory));
        configured_c_args.insert(
            configured_c_args.end(), dependency.c_args.begin(), dependency.c_args.end());
        configured_link_args.insert(
            configured_link_args.end(), dependency.link_args.begin(), dependency.link_args.end());
        configured_libraries.insert(
            configured_libraries.end(), dependency.libraries.begin(), dependency.libraries.end());
        configured_frameworks.insert(configured_frameworks.end(), dependency.frameworks.begin(),
            dependency.frameworks.end());
    }
    configured_sources.insert(
        configured_sources.end(), options.c_sources.begin(), options.c_sources.end());
    configured_objects.insert(
        configured_objects.end(), options.native_objects.begin(), options.native_objects.end());
    configured_library_files.insert(configured_library_files.end(),
        options.native_library_files.begin(), options.native_library_files.end());
    configured_c_args.insert(
        configured_c_args.end(), options.native_c_args.begin(), options.native_c_args.end());
    configured_link_args.insert(configured_link_args.end(), options.native_link_args.begin(),
        options.native_link_args.end());
    configured_include_directories.insert(configured_include_directories.end(),
        options.include_directories.begin(), options.include_directories.end());
    configured_library_directories.insert(configured_library_directories.end(),
        options.library_directories.begin(), options.library_directories.end());
    configured_libraries.insert(
        configured_libraries.end(), options.libraries.begin(), options.libraries.end());
    configured_frameworks.insert(
        configured_frameworks.end(), options.frameworks.begin(), options.frameworks.end());
#ifdef __APPLE__
    if (c_target.isMacOSX() && options.sysroot.empty() && options.runtime_library.empty()
        && configured_sources.empty() && configured_objects.empty()
        && configured_library_files.empty() && configured_include_directories.empty()
        && configured_library_directories.empty() && configured_c_args.empty()
        && configured_link_args.empty() && configured_libraries.empty()
        && configured_frameworks.empty()) {
        if (const auto diagnostic
            = link_macos(c_target, object_path, *runtime, output, target_directory)) {
            result.diagnostics.push_back(error(*diagnostic, output));
            return result;
        }
        result.output_path = output;
        result.success = true;
        return result;
    }
#endif
    for (std::size_t index = 0; index < configured_sources.size(); ++index) {
        const auto &source = configured_sources[index];
        const auto object = target_directory / ("native-" + std::to_string(index) + ".o");
        auto command = target_arguments;
        command.insert(command.end(),
            { "-x", "c", "-std=c11", "-O" + std::to_string(static_cast<int>(options.opt_level)),
                "-c", source.string(), "-o", object.string() });
        for (const auto &directory : configured_include_directories)
            command.push_back("-I" + directory.string());
        command.insert(command.end(), configured_c_args.begin(), configured_c_args.end());
        if (const auto diagnostic = run_clang(std::move(command),
                target_directory / ("native-" + std::to_string(index) + ".stderr"),
                "C source compilation")) {
            result.diagnostics.push_back(error(*diagnostic, source));
            return result;
        }
        link_command.push_back(object.string());
    }
    for (const auto &object : configured_objects)
        link_command.push_back(object.string());
    for (const auto &library_file : configured_library_files)
        link_command.push_back(library_file.string());
    link_command.insert(
        link_command.end(), configured_link_args.begin(), configured_link_args.end());
    for (const auto &directory : configured_library_directories)
        link_command.push_back("-L" + directory.string());
    for (const auto &library : configured_libraries)
        link_command.push_back("-l" + library);
    for (const auto &framework : configured_frameworks) {
        link_command.emplace_back("-framework");
        link_command.push_back(framework);
    }
    link_command.push_back(runtime->string());
    if (const auto diagnostic
        = run_clang(std::move(link_command), target_directory / "link.stderr", "linker");
        diagnostic.has_value()) {
        result.diagnostics.push_back(error(*diagnostic, output));
        return result;
    }
    result.output_path = output;
    result.success = true;
    return result;
}

} // namespace ryo::compiler
