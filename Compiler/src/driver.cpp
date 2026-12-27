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
#include <charconv>
#include <format>
#include <fstream>
#include <iterator>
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

enum class StripMode { None, DebugInfo, Symbols };

struct ProjectMetadata {
    struct BuildProfile {
        std::optional<OptLevel> opt_level;
        std::optional<unsigned> codegen_units;
        std::optional<bool> debug;
        StripMode strip = StripMode::None;
        std::unordered_set<std::string> fields;
    } dev_profile, release_profile, test_profile;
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
    ProjectMetadata::BuildProfile *active_profile = nullptr;
    bool root_table = true;
    std::unordered_set<std::string> native_names;
    std::unordered_set<std::string> profile_tables;
    std::size_t offset = 0;
    while (offset <= contents.size()) {
        const auto end = contents.find('\n', offset);
        auto line = trim(strip_toml_comment(contents.substr(
            offset, end == std::string_view::npos ? contents.size() - offset : end - offset)));
        if (!line.empty()) {
            if (line.front() == '[' && line.back() == ']') {
                const auto table = trim(line.substr(1, line.size() - 2));
                active_native.reset();
                active_profile = nullptr;
                root_table = false;
                if (table == "profile.dev" || table == "profile.release"
                    || table == "profile.test") {
                    if (!profile_tables.emplace(table).second) {
                        message = "duplicate build profile table `" + std::string(table) + "`";
                        return std::nullopt;
                    }
                    if (table == "profile.dev")
                        active_profile = &metadata.dev_profile;
                    else if (table == "profile.release")
                        active_profile = &metadata.release_profile;
                    else
                        active_profile = &metadata.test_profile;
                } else if (table.starts_with("native.")) {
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
                    } else if (active_profile) {
                        if (key != "opt-level" && key != "codegen-units" && key != "debug"
                            && key != "strip") {
                            message = "unsupported field `" + std::string(key)
                                + "` in build profile in ryo.toml; supported fields are "
                                  "`opt-level`, `codegen-units`, `debug`, and `strip`";
                            return std::nullopt;
                        }
                        if (!active_profile->fields.emplace(key).second) {
                            message = "duplicate `" + std::string(key)
                                + "` field in build profile in ryo.toml";
                            return std::nullopt;
                        }
                        if (key == "debug") {
                            if (value != "true" && value != "false") {
                                message = "`debug` in a build profile must be a boolean";
                                return std::nullopt;
                            }
                            active_profile->debug = value == "true";
                        } else if (key == "strip") {
                            if (value == "false" || value == "\"none\"")
                                active_profile->strip = StripMode::None;
                            else if (value == "\"debuginfo\"")
                                active_profile->strip = StripMode::DebugInfo;
                            else if (value == "true" || value == "\"symbols\"")
                                active_profile->strip = StripMode::Symbols;
                            else {
                                message = "`strip` in a build profile must be a boolean or "
                                          "one of \"none\", \"debuginfo\", or \"symbols\"";
                                return std::nullopt;
                            }
                        } else {
                            unsigned parsed_value = 0;
                            const auto parsed = std::from_chars(
                                value.data(), value.data() + value.size(), parsed_value);
                            if (parsed.ec != std::errc { }
                                || parsed.ptr != value.data() + value.size()) {
                                message = "`" + std::string(key)
                                    + "` in a build profile must be an integer";
                                return std::nullopt;
                            }
                            if (key == "opt-level") {
                                if (parsed_value > 3) {
                                    message
                                        = "`opt-level` in a build profile must be between 0 and 3";
                                    return std::nullopt;
                                }
                                active_profile->opt_level = static_cast<OptLevel>(parsed_value);
                            } else {
                                if (parsed_value == 0 || parsed_value > 256) {
                                    message
                                        = "`codegen-units` in a build profile must be between 1 "
                                          "and 256";
                                    return std::nullopt;
                                }
                                active_profile->codegen_units = parsed_value;
                            }
                        }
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
    std::error_code single_status_error;
    const auto single_status = std::filesystem::symlink_status(directory, single_status_error);
    if (!single_status_error && std::filesystem::is_regular_file(single_status)
        && is_source_file(directory)) {
        files.push_back(directory);
        return files;
    }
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

struct CompileTargetInfo {
    std::string os;
    std::string arch;
    std::string abi;
    std::string vendor;
    std::string endianness;
    unsigned pointer_width = 0;
};

[[nodiscard]] CompileTargetInfo compile_target_info(const llvm::Triple &target)
{
    auto arch = target.getArchName().str();
    switch (target.getArch()) {
    case llvm::Triple::x86:
        arch = "x86";
        break;
    case llvm::Triple::x86_64:
        arch = "x86_64";
        break;
    case llvm::Triple::aarch64:
    case llvm::Triple::aarch64_be:
        arch = "arm64";
        break;
    case llvm::Triple::arm:
    case llvm::Triple::armeb:
    case llvm::Triple::thumb:
    case llvm::Triple::thumbeb:
        arch = "arm";
        break;
    default:
        break;
    }
    auto os = target.getOSName().str();
    switch (target.getOS()) {
    case llvm::Triple::Win32:
        os = "windows";
        break;
    case llvm::Triple::Darwin:
    case llvm::Triple::MacOSX:
        os = "macos";
        break;
    case llvm::Triple::IOS:
        os = "ios";
        break;
    case llvm::Triple::Linux:
        os = target.isAndroid() ? "android" : "linux";
        break;
    case llvm::Triple::FreeBSD:
        os = "freebsd";
        break;
    case llvm::Triple::OpenBSD:
        os = "openbsd";
        break;
    case llvm::Triple::NetBSD:
        os = "netbsd";
        break;
    case llvm::Triple::WASI:
        os = "wasi";
        break;
    default:
        break;
    }
    auto vendor = target.getVendorName().str();
    auto abi = target.getEnvironmentName().str();
    if (target.getEnvironment() == llvm::Triple::MSVC)
        abi = "msvc";
    else if (target.isAndroid())
        abi = "android";
    else if (target.isWindowsGNUEnvironment())
        abi = "mingw";
    else if (abi.empty() && target.isOSDarwin())
        abi = "darwin";
    else if (abi.empty() && target.getOS() == llvm::Triple::WASI)
        abi = "wasi";
    else if (abi.empty() && target.getOSName() == "none")
        abi = "none";
    // Preserve extension identifiers instead of substituting another platform.
    const auto normalize = [](std::string &identifier) {
        if (identifier.empty())
            identifier = "unknown";
        for (auto &character : identifier)
            character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    };
    normalize(os);
    normalize(arch);
    normalize(abi);
    normalize(vendor);
    return { std::move(os), std::move(arch), std::move(abi), std::move(vendor),
        target.getArch() == llvm::Triple::UnknownArch ? "unknown"
            : target.isLittleEndian()                 ? "little"
                                                      : "big",
        target.getArchPointerBitWidth() };
}

[[nodiscard]] TypeExpr generated_byte_slice_type(SourceSpan span)
{
    TypeExpr byte;
    byte.kind = TypeExpr::Kind::Named;
    byte.name = "u8";
    byte.span = span;
    TypeExpr slice;
    slice.kind = TypeExpr::Kind::Slice;
    slice.element = std::make_shared<TypeExpr>(std::move(byte));
    slice.read_only = true;
    slice.span = span;
    return slice;
}

[[nodiscard]] ExprPtr generated_sys_string(std::string value, SourceSpan span)
{
    auto expression = std::make_shared<Expr>();
    expression->kind = Expr::Kind::String;
    expression->value = std::move(value);
    expression->span = span;
    return expression;
}

[[nodiscard]] SourceFile generated_sys_module(const CompileTargetInfo &target)
{
    SourceFile source;
    source.module_path = "std/sys";
    source.is_virtual = true;
    source.is_root_module = false;
    const SourceSpan span { 0, 0, 0 };
    TypeDecl target_type;
    target_type.name = "Target";
    for (const auto name : { "os", "arch", "abi", "vendor", "endianness" })
        target_type.fields.push_back(
            FieldDecl { false, name, generated_byte_slice_type(span), span });
    TypeExpr width;
    width.kind = TypeExpr::Kind::Named;
    width.name = "usize";
    width.span = span;
    target_type.fields.push_back(FieldDecl { false, "pointer_width", std::move(width), span });
    source.declarations.push_back(TopDecl { std::move(target_type) });

    VarDecl target_value;
    target_value.kind = VarDecl::Kind::Const;
    target_value.name = "target";
    ConstraintExpr target_constraint;
    TypeExpr target_name;
    target_name.kind = TypeExpr::Kind::Named;
    target_name.name = "Target";
    target_name.span = span;
    target_constraint.terms.push_back(std::move(target_name));
    target_constraint.span = span;
    target_value.declared_type = std::move(target_constraint);
    auto literal = std::make_shared<Expr>();
    literal->kind = Expr::Kind::StructLiteral;
    literal->value = "Target";
    literal->span = span;
    for (const auto &[name, value] : std::vector<std::pair<std::string, std::string>> {
             { "os", target.os }, { "arch", target.arch }, { "abi", target.abi },
             { "vendor", target.vendor }, { "endianness", target.endianness } }) {
        literal->names.push_back(name);
        literal->children.push_back(generated_sys_string(value, span));
    }
    auto width_value = std::make_shared<Expr>();
    width_value->kind = Expr::Kind::Integer;
    width_value->value = std::to_string(target.pointer_width);
    width_value->integer_value = BigInt(static_cast<std::int64_t>(target.pointer_width));
    width_value->span = span;
    literal->names.emplace_back("pointer_width");
    literal->children.push_back(std::move(width_value));
    target_value.expression = std::move(literal);
    target_value.span = span;
    source.declarations.push_back(TopDecl { std::move(target_value) });
    return source;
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
[[nodiscard]] std::optional<std::string> link_macos(const llvm::Triple &target,
    const std::vector<path> &objects, const path &runtime, const path &output,
    const path &directory, StripMode strip)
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
    std::vector<std::string> arguments { "--sdk", "macosx", "ld", "-arch",
        target.getArch() == llvm::Triple::aarch64 ? "arm64" : "x86_64", "-platform_version",
        "macos", minimum.getAsString(), sdk_version, "-syslibroot", sdk };
    if (strip != StripMode::None)
        arguments.emplace_back("-S");
    if (strip == StripMode::Symbols)
        arguments.emplace_back("-x");
    for (const auto &object : objects)
        arguments.push_back(object.string());
    arguments.insert(arguments.end(), { runtime.string(), "-lSystem", "-o", output.string() });
    return run_tool("/usr/bin/xcrun", std::move(arguments), diagnostic_file,
        "macOS linker (requires Xcode or Command Line Tools)");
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

void lower_test_declarations(std::vector<SourceFile> &sources, const std::vector<path> &files,
    const std::vector<std::shared_ptr<const std::string>> &source_texts)
{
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

            source.declarations.emplace_back();
            auto &body_function = source.declarations.back().value.emplace<FuncDecl>();
            body_function.is_private = true;
            body_function.role = FunctionRole::TestBody;
            body_function.name = "$test.body";
            body_function.body = std::move(test.body);
            body_function.uses
                = std::vector<TypeExpr> { generated_test_failure_effect(test.span, effects_alias) };
            body_function.span = test.span;
            body_function.test_origin = TestOrigin { std::move(display_name) };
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
    const auto use_test_profile
        = options.test_mode && !options.build_mode_explicit && options.build_mode == BuildMode::Dev;
    const auto &selected_profile = use_test_profile ? project_metadata.test_profile
        : options.build_mode == BuildMode::Dev      ? project_metadata.dev_profile
                                                    : project_metadata.release_profile;
    auto effective_opt_level = options.opt_level;
    auto effective_codegen_units = options.codegen_units;
    if (!options.opt_level_explicit && selected_profile.opt_level)
        effective_opt_level = *selected_profile.opt_level;
    if (!options.codegen_units_explicit && selected_profile.codegen_units)
        effective_codegen_units = *selected_profile.codegen_units;
    const auto effective_debug
        = selected_profile.debug.value_or(options.build_mode == BuildMode::Dev)
        && selected_profile.strip == StripMode::None;
    const auto triple = selected_target(options);
    const llvm::Triple c_target(triple);
    const auto compile_target = compile_target_info(c_target);
    ModuleBindings module_bindings;
    std::map<std::string, path> module_directories { { "", root } };
    std::map<std::string, std::vector<std::string>> module_edges;
    std::unordered_set<std::string> scanned_modules;
    const auto standard_library = standard_library_directory();
    std::unordered_map<std::string, std::string> resolved_imports;
    const auto register_imports = [&](SourceFile &source, const path &file,
                                      const std::shared_ptr<const std::string> &source_text,
                                      const std::string &module_key, std::size_t first_import = 0) {
        if (options.test_mode && !source.tests.empty() && module_key != "std/testing"
            && std::ranges::none_of(source.imports, [](const ImportDecl &import) {
                   return import.kind == ImportDecl::Kind::Module && import.path == "std/testing";
               })) {
            ImportDecl testing_import;
            testing_import.path = "std/testing";
            testing_import.module_alias = "__RyoTesting";
            testing_import.span = source.tests.front().span;
            source.imports.push_back(std::move(testing_import));
        }
        if (options.test_mode && !source.tests.empty() && module_key != "std/effects"
            && std::ranges::none_of(source.imports, [](const ImportDecl &import) {
                   return import.kind == ImportDecl::Kind::Module && import.path == "std/effects";
               })) {
            ImportDecl effects_import;
            effects_import.path = "std/effects";
            effects_import.module_alias = "__RyoEffects";
            effects_import.span = source.tests.front().span;
            source.imports.push_back(std::move(effects_import));
        }

        for (auto &import : std::span(source.imports).subspan(first_import)) {
            if (import.path == "std/sys") {
                resolved_imports.emplace(import.path, "std/sys");
                module_edges[module_key].emplace_back("std/sys");
                continue;
            }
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
                const auto relative = path(normalized->substr(4));
                const auto target_directory = *standard_library / relative;
                auto target_file = target_directory;
                target_file += ".ryo";
                bool invalid_parent = static_cast<bool>(standard_ec);
                auto current = *standard_library;
                const auto &components = relative;
                auto component = components.begin();
                for (; component != components.end(); ++component) {
                    current /= *component;
                    const bool final_component = std::next(component) == components.end();
                    if (final_component)
                        break;
                    const auto status = std::filesystem::symlink_status(current, standard_ec);
                    if (standard_ec || std::filesystem::is_symlink(status)
                        || !std::filesystem::is_directory(status)) {
                        invalid_parent = true;
                        break;
                    }
                }
                std::error_code directory_status_error;
                std::error_code file_status_error;
                const auto directory_status
                    = std::filesystem::symlink_status(target_directory, directory_status_error);
                const auto file_status
                    = std::filesystem::symlink_status(target_file, file_status_error);
                const bool directory_entry = !invalid_parent && !directory_status_error
                    && std::filesystem::is_directory(directory_status)
                    && !std::filesystem::is_symlink(directory_status);
                const bool file_entry = !invalid_parent && !file_status_error
                    && std::filesystem::is_regular_file(file_status)
                    && !std::filesystem::is_symlink(file_status) && is_source_file(target_file);
                const auto target = directory_entry ? target_directory : target_file;
                const auto resolved = directory_entry || file_entry
                    ? std::filesystem::canonical(target, standard_ec)
                    : path { };
                if ((!directory_entry && !file_entry) || standard_ec
                    || std::mismatch(standard_root.begin(), standard_root.end(), resolved.begin(),
                           resolved.end())
                            .first
                        != standard_root.end()) {
                    result.diagnostics.push_back(
                        error("standard library module is not provided by this toolchain: `"
                                + import.path + "`",
                            file, 0, 0, source_text, import.span));
                    continue;
                }
                const auto &actual_key = *normalized;
                resolved_imports.emplace(import.path, actual_key);
                module_edges[module_key].push_back(actual_key);
                const auto [found, inserted] = module_directories.emplace(actual_key, resolved);
                if (!inserted && found->second != resolved)
                    result.diagnostics.push_back(error("module path resolves inconsistently", file,
                        0, 0, source_text, import.span));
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
            const auto relative = path(target_key);
            auto target = root / relative;
            auto target_file = target;
            target_file += ".ryo";
            auto current = root;
            bool invalid_parent = false;
            auto component = relative.begin();
            for (; component != relative.end(); ++component) {
                current /= *component;
                if (std::next(component) == relative.end())
                    break;
                const auto status = std::filesystem::symlink_status(current, ec);
                if (ec || std::filesystem::is_symlink(status)
                    || !std::filesystem::is_directory(status)) {
                    invalid_parent = true;
                    break;
                }
            }
            std::error_code directory_status_error;
            std::error_code file_status_error;
            const auto directory_status
                = std::filesystem::symlink_status(target, directory_status_error);
            const auto file_status
                = std::filesystem::symlink_status(target_file, file_status_error);
            const bool directory_entry = !invalid_parent && !directory_status_error
                && std::filesystem::is_directory(directory_status)
                && !std::filesystem::is_symlink(directory_status);
            const bool file_entry = !invalid_parent && !file_status_error
                && std::filesystem::is_regular_file(file_status)
                && !std::filesystem::is_symlink(file_status) && is_source_file(target_file);
            if (!directory_entry && !file_entry) {
                result.diagnostics.push_back(
                    error("module path is not a safe source beneath the root: `" + target_key + "`",
                        file, 0, 0, source_text, import.span));
                ec.clear();
                continue;
            }
            if (file_entry)
                target = target_file;
            const auto resolved = std::filesystem::canonical(target, ec);
            if (ec
                || std::mismatch(root.begin(), root.end(), resolved.begin(), resolved.end()).first
                    != root.end()) {
                result.diagnostics.push_back(error("module path escapes the root module directory",
                    file, 0, 0, source_text, import.span));
                ec.clear();
                continue;
            }
            const auto actual_key = resolved.lexically_relative(root).generic_string();
            resolved_imports.emplace(import.path, actual_key);
            module_edges[module_key].push_back(actual_key);
            const auto [found, inserted] = module_directories.emplace(actual_key, resolved);
            if (!inserted && found->second != resolved) {
                result.diagnostics.push_back(error(
                    "module path resolves inconsistently", file, 0, 0, source_text, import.span));
            }
        }
    };
    const auto rebuild_module_bindings = [&] {
        module_bindings.clear();
        for (const auto &source : parsed_files)
            for (const auto &import : source.imports)
                if (const auto found = resolved_imports.find(import.path);
                    found != resolved_imports.end())
                    module_bindings.emplace(&import, found->second);
    };
    bool sys_module_loaded = false;
    struct PendingCompileIf {
        std::size_t file;
        CompileIfDecl syntax;
    };
    std::vector<PendingCompileIf> pending_compile_ifs;
    while (true) {
        const auto module = std::find_if(module_directories.begin(), module_directories.end(),
            [&](const auto &entry) { return !scanned_modules.contains(entry.first); });
        if (module == module_directories.end()) {
            if (!sys_module_loaded && resolved_imports.contains("std/sys")) {
                auto sys = generated_sys_module(compile_target);
                sys.file_index = parsed_files.size();
                parsed_files.push_back(std::move(sys));
                files.emplace_back("<std/sys>");
                source_texts.push_back(std::make_shared<const std::string>(""));
                sys_module_loaded = true;
            }
            if (!result.diagnostics.empty() || pending_compile_ifs.empty())
                break;
            rebuild_module_bindings();
            std::vector<std::pair<std::size_t, const CompileIfDecl *>> conditions;
            conditions.reserve(pending_compile_ifs.size());
            for (const auto &pending : pending_compile_ifs)
                conditions.emplace_back(pending.file, &pending.syntax);
            TypeChecker checker(parsed_files, module_bindings, options.test_mode,
                c_target.isOSWindows(),
                c_target.isOSLinux() && c_target.getArch() == llvm::Triple::aarch64,
                options.constant_limits);
            auto selection = checker.select_compile_conditions(conditions);
            bool progress = false;
            std::vector<PendingCompileIf> remaining;
            for (std::size_t index = 0; index < pending_compile_ifs.size(); ++index) {
                auto pending = std::move(pending_compile_ifs[index]);
                if (!selection.selections[index]) {
                    remaining.push_back(std::move(pending));
                    continue;
                }
                progress = true;
                const auto &conditional = pending.syntax;
                const auto branch_index = *selection.selections[index];
                const auto *branch = branch_index < conditional.branches.size()
                    ? &conditional.branches[branch_index]
                    : &conditional.fallback;
                auto &source = parsed_files[pending.file];
                const auto first = source.declarations.size();
                source.declarations.insert(source.declarations.end(), branch->declarations.begin(),
                    branch->declarations.end());
                // Instance ranges belong to the selected source view. Clone their
                // metadata so the parsed syntax remains unchanged.
                for (const auto &instance : branch->instances) {
                    auto selected = std::make_shared<InstanceSyntax>(*instance);
                    selected->first_member += first;
                    for (std::size_t member = selected->first_member;
                        member < selected->first_member + selected->member_count; ++member)
                        std::get<FuncDecl>(source.declarations[member].value).instance = selected;
                    source.instances.push_back(std::move(selected));
                }
                const auto first_import = source.imports.size();
                source.imports.insert(
                    source.imports.end(), branch->imports.begin(), branch->imports.end());
                source.tests.insert(source.tests.end(), branch->tests.begin(), branch->tests.end());
                for (const auto &nested : branch->compile_ifs)
                    remaining.push_back({ pending.file, nested });
                register_imports(source, files[pending.file], source_texts[pending.file],
                    source.module_path, first_import);
            }
            pending_compile_ifs = std::move(remaining);
            if (!progress) {
                for (const auto &diagnostic : selection.diagnostics)
                    result.diagnostics.push_back(
                        attach_source(diagnostic, files[diagnostic.span.file_index],
                            source_texts[diagnostic.span.file_index]));
                break;
            }
            continue;
        }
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
            register_imports(*parsed.source, file, source_text, module_key);
            parsed_module_files.emplace_back(std::move(*parsed.source), std::move(source_text));
        }
        for (auto &[source, text] : parsed_module_files) {
            source.file_index = parsed_files.size();
            for (const auto &conditional : source.compile_ifs)
                pending_compile_ifs.push_back({ source.file_index, conditional });
            parsed_files.push_back(std::move(source));
            source_texts.push_back(std::move(text));
        }
    }
    if (!result.diagnostics.empty())
        return result;

    rebuild_module_bindings();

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
    mir.debug_info = effective_debug;
    {
        const auto base = std::filesystem::current_path(ec);
        if (ec) {
            result.diagnostics.push_back(
                error("cannot determine current directory: " + ec.message()));
            return result;
        }
        mir.source_directory = path_text(base);
        std::vector<std::vector<std::size_t>> line_offsets(files.size());
        std::vector<std::string> source_paths(files.size());
        const auto set_location = [&](const SourceSpan &span) -> const std::string & {
            static const std::string empty;
            if (span.file_index >= files.size() || span.begin_offset >= span.end_offset)
                return empty;
            const auto key = std::pair { span.file_index, span.begin_offset };
            auto [entry, inserted] = mir.source_locations.try_emplace(key);
            if (!inserted)
                return entry->second.text;
            auto &offsets = line_offsets[span.file_index];
            const auto &source = *source_texts[span.file_index];
            if (offsets.empty()) {
                offsets.push_back(0);
                for (std::size_t index = 0; index < source.size(); ++index)
                    if (source[index] == '\n')
                        offsets.push_back(index + 1);
                auto relative = files[span.file_index].lexically_relative(base);
                source_paths[span.file_index]
                    = path_text(relative.empty() ? files[span.file_index] : relative);
            }
            const auto offset = std::min(span.begin_offset, source.size());
            const auto line = std::upper_bound(offsets.begin(), offsets.end(), offset);
            auto &location = entry->second;
            location.file = source_paths[span.file_index];
            location.line = static_cast<unsigned>(line - offsets.begin());
            location.column = static_cast<unsigned>(offset - *std::prev(line) + 1);
            location.text = location.file + ":" + std::to_string(location.line) + ":"
                + std::to_string(location.column);
            return location.text;
        };
        for (auto &function : mir.functions)
            for (auto &block : function.blocks) {
                for (auto &instruction : block.instructions) {
                    const auto &span = instruction.span;
                    set_location(span);
                    if ((options.test_mode || mir.debug_info)
                        && (instruction.opcode == MirOpcode::Call
                            || instruction.opcode == MirOpcode::Perform))
                        instruction.source_location = set_location(span);
                }
                if (block.terminator
                    && (mir.debug_info || block.terminator->kind == MirTerminatorKind::Panic
                        || block.terminator->kind == MirTerminatorKind::Abort)) {
                    const auto &span = block.terminator->span;
                    set_location(span);
                }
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

    lower_mir_errors(mir);
    const auto errors_lowered = MirVerifier::verify(mir);
    for (const auto &diagnostic : errors_lowered.diagnostics)
        result.diagnostics.push_back(located_diagnostic(diagnostic));
    if (!result.diagnostics.empty()) {
        error_stage("error-lowering");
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

    auto backend = LlvmBackend { mir, triple, effective_opt_level, options.check_unsafe,
        options.emit == EmitKind::LlvmIr, effective_codegen_units,
        options.emit == EmitKind::Object };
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
        = target_root / (options.build_mode == BuildMode::Dev ? "debug" : "release");
    if (!std::filesystem::create_directories(mode_directory, ec) && ec) {
        result.diagnostics.push_back(
            error("cannot create build directory: " + ec.message(), mode_directory));
        return result;
    }
    const auto target_directory = mode_directory / target_directory_name(triple)
        / ("O" + std::to_string(static_cast<int>(effective_opt_level)));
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
    std::vector<path> object_paths;
    if (const auto diagnostic = backend.emit_objects(object_path, object_paths);
        diagnostic.has_value()) {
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
                "-O" + std::to_string(static_cast<int>(effective_opt_level)),
                "-fno-exceptions",
                "-fno-rtti",
                "-funwind-tables",
                "-c",
                runtime_source_path->string(),
                "-o",
                runtime->string(),
            });
        runtime_command.emplace_back(effective_debug ? "-g" : "-g0");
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
    if (effective_debug)
        link_command.emplace_back("-g");
    if (selected_profile.strip != StripMode::None) {
        if (c_target.isMacOSX()) {
            link_command.emplace_back("-Wl,-S");
            if (selected_profile.strip == StripMode::Symbols)
                link_command.emplace_back("-Wl,-x");
        } else if (c_target.isOSWindows()) {
            link_command.emplace_back("-Wl,/DEBUG:NONE");
        } else {
            link_command.emplace_back(selected_profile.strip == StripMode::Symbols
                    ? "-Wl,--strip-all"
                    : "-Wl,--strip-debug");
        }
    }
    for (const auto &object : object_paths)
        link_command.push_back(object.string());
    link_command.insert(link_command.end(), { "-o", output.string() });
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
        if (const auto diagnostic = link_macos(c_target, object_paths, *runtime, output,
                target_directory, selected_profile.strip)) {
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
            { "-x", "c", "-std=c11", "-O" + std::to_string(static_cast<int>(effective_opt_level)),
                "-funwind-tables", "-c", source.string(), "-o", object.string() });
        command.emplace_back(effective_debug ? "-g" : "-g0");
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
    if (c_target.isOSLinux())
        link_command.emplace_back("-ldl");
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
