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

#include <algorithm>
#include <cctype>
#include <fstream>
#include <map>
#include <sstream>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>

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

struct ProjectMetadata {
    std::string name;
    std::optional<std::string> version;
};

[[nodiscard]] std::optional<ProjectMetadata> parse_project_metadata(
    std::string_view contents, std::string &message)
{
    ProjectMetadata metadata;
    bool name_seen = false;
    bool version_seen = false;
    std::size_t offset = 0;
    while (offset <= contents.size()) {
        const auto end = contents.find('\n', offset);
        auto line = trim(contents.substr(
            offset, end == std::string_view::npos ? contents.size() - offset : end - offset));
        if (const auto comment = line.find('#'); comment != std::string_view::npos)
            line = trim(line.substr(0, comment));
        if (!line.empty()) {
            const auto equals = line.find('=');
            if (equals != std::string_view::npos) {
                const auto key = trim(line.substr(0, equals));
                if (key == "name" || key == "version") {
                    const bool is_name = key == "name";
                    auto &seen = is_name ? name_seen : version_seen;
                    if (seen) {
                        message = "duplicate `" + std::string(key) + "` assignment in ryo.toml";
                        return std::nullopt;
                    }
                    seen = true;
                    auto value = trim(line.substr(equals + 1));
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
    const auto lexed = Lexer { }.lex(component);
    return lexed.diagnostics.empty() && lexed.tokens.size() >= 2
        && lexed.tokens.front().kind == TokenKind::Identifier
        && lexed.tokens.front().lexeme == component
        && std::ranges::all_of(
            lexed.tokens.begin() + 1, lexed.tokens.end(), [](const Token &token) {
                return token.kind == TokenKind::EndOfFile || token.kind == TokenKind::Semicolon;
            });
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

[[nodiscard]] std::optional<std::string> normalize_entry_module_path(const path &value)
{
    auto text = path_text(value);
    if (text.empty())
        return std::string { };
    if (value.is_absolute() || text.find('\\') != std::string::npos
        || text.find(':') != std::string::npos)
        return std::nullopt;
    if (text == ".")
        return std::string { };
    if (text.starts_with("./"))
        text.erase(0, 2);
    if (text.empty())
        return std::string { };
    auto normalized = validate_local_module_path(text);
    if (!normalized.has_value())
        return std::nullopt;
    return normalized;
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
    const auto executable
        = llvm::sys::fs::getMainExecutable("", reinterpret_cast<void *>(&runtime_source));
    if (executable.empty())
        return std::nullopt;
    return path(executable).parent_path().parent_path() / "share" / "runtime" / "ryo_runtime.cpp";
}

[[nodiscard]] std::optional<path> standard_library_directory()
{
    const auto executable = llvm::sys::fs::getMainExecutable(
        "", reinterpret_cast<void *>(&standard_library_directory));
    if (executable.empty())
        return std::nullopt;
    return path(executable).parent_path().parent_path() / "share" / "std";
}

[[nodiscard]] path default_executable_path(
    const path &entry_directory, const path &target_directory)
{
    std::error_code error;
    const auto absolute = std::filesystem::absolute(entry_directory, error);
    const auto name = !error && !absolute.filename().empty() && absolute.filename() != "."
        ? absolute.filename()
        : std::filesystem::current_path(error).filename();
    return target_directory / name;
}

[[nodiscard]] std::optional<std::string> run_clang(
    std::vector<std::string> storage, const path &diagnostic_file, std::string_view phase)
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
    const auto status = llvm::sys::ExecuteAndWait(*clang, arguments, std::nullopt, redirects);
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

[[nodiscard]] TypeExpr generated_named_type(std::string name, SourceSpan span)
{
    TypeExpr type;
    type.name = std::move(name);
    type.span = span;
    return type;
}

[[nodiscard]] ExprPtr generated_boolean(bool value, SourceSpan span)
{
    auto expression = std::make_unique<Expr>();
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

            const auto handler_name = "__RyoAssertionHandler" + std::to_string(test_index);
            TypeDecl handler_type;
            handler_type.name = handler_name;
            handler_type.kind = TypeDecl::Kind::Struct;
            handler_type.is_private = true;
            handler_type.span = test.span;
            source.declarations.push_back(TopDecl { std::move(handler_type) });

            FuncDecl failure_handler;
            failure_handler.is_private = true;
            failure_handler.is_handler = true;
            failure_handler.is_test_failure_handler = true;
            failure_handler.test_name = display_name;
            failure_handler.receiver = Parameter { "state",
                generated_named_type(handler_name, test.span), false, test.span };
            failure_handler.name = "fail";
            auto failure_return = std::make_unique<Stmt>();
            failure_return->kind = Stmt::Kind::Return;
            failure_return->expression = generated_boolean(false, test.span);
            failure_return->span = test.span;
            failure_handler.body.push_back(std::move(failure_return));
            failure_handler.span = test.span;
            source.declarations.push_back(TopDecl { std::move(failure_handler) });

            FuncDecl body_function;
            body_function.is_private = true;
            body_function.is_test_body = true;
            body_function.name = "__ryo_test_body_" + std::to_string(test_index);
            body_function.body = std::move(test.body);
            body_function.span = test.span;
            std::string failure_name = "Failure";
            if (source.module_path != "std/testing") {
                const auto imported = std::ranges::find_if(source.imports,
                    [](const ImportDecl &import) { return import.path == "std/testing"; });
                failure_name = imported->alias.value_or("testing") + ".Failure";
            }
            body_function.uses
                = std::vector<TypeExpr> { generated_named_type(failure_name, test.span) };
            auto body_call = std::make_unique<Expr>();
            body_call->kind = Expr::Kind::Call;
            body_call->span = test.span;
            auto body_name = std::make_unique<Expr>();
            body_name->kind = Expr::Kind::Name;
            body_name->value = body_function.name;
            body_name->span = test.span;
            body_call->children.push_back(std::move(body_name));
            source.declarations.push_back(TopDecl { std::move(body_function) });

            auto handle = std::make_unique<Expr>();
            handle->kind = Expr::Kind::Handle;
            handle->span = test.span;
            auto completed = std::make_unique<Stmt>();
            completed->kind = Stmt::Kind::Expression;
            completed->expression = generated_boolean(true, test.span);
            completed->span = test.span;
            auto invoke_body = std::make_unique<Stmt>();
            invoke_body->kind = Stmt::Kind::Expression;
            invoke_body->expression = std::move(body_call);
            invoke_body->span = test.span;
            handle->body.push_back(std::move(invoke_body));
            handle->body.push_back(std::move(completed));
            auto handler_value = std::make_unique<Expr>();
            handler_value->kind = Expr::Kind::StructLiteral;
            handler_value->value = handler_name;
            handler_value->span = test.span;
            handle->handlers.push_back(std::move(handler_value));

            FuncDecl test_function;
            test_function.is_private = true;
            test_function.name = "__ryo_test_entry_" + std::to_string(test_index);
            test_function.return_type = generated_named_type("bool", test.span);
            test_function.is_test_entry = true;
            test_function.test_name = std::move(display_name);
            test_function.span = test.span;
            auto test_return = std::make_unique<Stmt>();
            test_return->kind = Stmt::Kind::Return;
            test_return->expression = std::move(handle);
            test_return->span = test.span;
            test_function.body.push_back(std::move(test_return));
            source.declarations.push_back(TopDecl { std::move(test_function) });
            ++test_index;
        }
        source.tests.clear();
    }
}

} // namespace

CompileResult Driver::compile(const CompileOptions &options) const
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
    if (has_metadata) {
        std::ifstream metadata_input(metadata_path, std::ios::binary);
        if (!metadata_input) {
            result.diagnostics.push_back(error("cannot read project metadata", metadata_path));
            return result;
        }
        std::ostringstream metadata_contents;
        metadata_contents << metadata_input.rdbuf();
        std::string metadata_message;
        if (!parse_project_metadata(metadata_contents.str(), metadata_message).has_value()) {
            result.diagnostics.push_back(error(std::move(metadata_message), metadata_path));
            return result;
        }
    }
    const auto entry_key = normalize_entry_module_path(options.entry_module);
    if (!entry_key.has_value()) {
        result.diagnostics.push_back(error("invalid entry module path", options.entry_module));
        return result;
    }
    auto entry_directory = root;
    if (!entry_key->empty()) {
        entry_directory /= path(*entry_key);
        auto current = root;
        for (const auto &component : path(*entry_key)) {
            current /= component;
            const auto status = std::filesystem::symlink_status(current, ec);
            if (ec || std::filesystem::is_symlink(status)
                || !std::filesystem::is_directory(status)) {
                result.diagnostics.push_back(
                    error("entry module path is not a safe directory beneath the root",
                        options.entry_module));
                return result;
            }
        }
        const auto resolved = std::filesystem::canonical(entry_directory, ec);
        if (ec
            || std::mismatch(root.begin(), root.end(), resolved.begin(), resolved.end()).first
                != root.end()) {
            result.diagnostics.push_back(
                error("entry module path escapes the project root", options.entry_module));
            return result;
        }
        entry_directory = resolved;
    }
    ImportBindings import_bindings;
    std::map<std::string, path> module_directories { { *entry_key, entry_directory } };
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
            result.diagnostics.push_back(error(module_key == *entry_key
                    ? "entry module contains no non-hidden .ryo source files"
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
            const auto lexed = Lexer { }.lex(contents.str());
            for (const auto &diagnostic : lexed.diagnostics)
                result.diagnostics.push_back(
                    error(diagnostic.message, file, diagnostic.line, diagnostic.column));
            if (!lexed.diagnostics.empty())
                continue;
            auto parsed = parse(lexed.tokens);
            for (const auto &diagnostic : parsed.diagnostics)
                result.diagnostics.push_back(
                    error(diagnostic.message, file, diagnostic.line, diagnostic.column));
            if (!parsed.source.has_value())
                continue;
            parsed.source->module_path = module_key;
            parsed.source->is_entry_module = module_key == *entry_key;
            files.push_back(file);
            if (options.test_mode && !parsed.source->tests.empty() && module_key != "std/testing"
                && std::ranges::none_of(parsed.source->imports,
                    [](const ImportDecl &import) { return import.path == "std/testing"; })) {
                parsed.source->imports.push_back(
                    { "std/testing", "__RyoTesting", parsed.source->tests.front().span });
            }

            std::unordered_set<std::string> aliases;
            std::unordered_set<std::string> imported_paths;
            std::unordered_set<std::string> imported_resolved_paths;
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
                    if (!imported_paths.insert(*normalized).second) {
                        result.diagnostics.push_back(error(
                            "module imported more than once in this file: `" + *normalized + "`",
                            file, 0, 0, source_text, import.span));
                        continue;
                    }
                    const auto alias = import.alias.value_or(
                        normalized->substr(normalized->find_last_of('/') + 1));
                    if (!aliases.insert(alias).second)
                        result.diagnostics.push_back(error("duplicate import alias `" + alias + "`",
                            file, 0, 0, source_text, import.span));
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
                    import_bindings.emplace(&import, actual_key);
                    if (!imported_resolved_paths.insert(actual_key).second) {
                        result.diagnostics.push_back(error(
                            "module imported more than once in this file: `" + actual_key + "`",
                            file, 0, 0, source_text, import.span));
                        continue;
                    }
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
                if (!imported_paths.insert(*normalized).second) {
                    result.diagnostics.push_back(
                        error("module imported more than once in this file: `" + *normalized + "`",
                            file, 0, 0, source_text, import.span));
                    continue;
                }
                const auto alias = import.alias.value_or(
                    normalized->substr(normalized->find_last_of('/') == std::string::npos
                            ? 0
                            : normalized->find_last_of('/') + 1));
                if (!aliases.insert(alias).second)
                    result.diagnostics.push_back(error("duplicate import alias `" + alias + "`",
                        file, 0, 0, source_text, import.span));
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
                import_bindings.emplace(&import, actual_key);
                if (!imported_resolved_paths.insert(actual_key).second) {
                    result.diagnostics.push_back(
                        error("module imported more than once in this file: `" + actual_key + "`",
                            file, 0, 0, source_text, import.span));
                    continue;
                }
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

    const auto located_diagnostic
        = [&](std::string message, SourceSpan span, const std::vector<SourceSpan> &related) {
              const auto locate = [&](std::string text, SourceSpan location) {
                  const auto index = location.file_index;
                  return error(std::move(text), index < files.size() ? files[index] : root, 0, 0,
                      index < source_texts.size() ? source_texts[index] : nullptr, location);
              };
              auto entry = locate(std::move(message), span);
              for (const auto &origin : related)
                  entry.notes.push_back(
                      locate("note: the same requirement also originates here", origin));
              return entry;
          };
    const auto semantic
        = TypeChecker { parsed_files, std::move(import_bindings), options.test_mode }.check();
    if (options.emit_hir)
        result.debug_output = dump_hir(semantic.hir_program);
    for (const auto &diagnostic : semantic.diagnostics) {
        auto span = diagnostic.span;
        span.file_index = diagnostic.file_index;
        result.diagnostics.push_back(
            located_diagnostic(diagnostic.message, span, diagnostic.related_origins));
    }
    if (!result.diagnostics.empty()) {
        return result;
    }

    const auto hir_verification = verify_hir(semantic.hir_program);
    for (const auto &message : hir_verification.diagnostics) {
        result.diagnostics.push_back(error("HIR verification: " + message, root));
    }
    if (!result.diagnostics.empty() || hir_verification.verified == nullptr)
        return result;

    auto mir = MirBuilder { }.lower(*hir_verification.verified);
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
    const auto mir_verification = MirVerifier { }.verify(mir);
    for (const auto &diagnostic : mir_verification.diagnostics) {
        result.diagnostics.push_back(
            located_diagnostic(diagnostic.message, diagnostic.span, diagnostic.related_origins));
    }
    if (!result.diagnostics.empty()) {
        error_stage("generic-verification",
            mir_verification.diagnostics.empty()
                ? std::nullopt
                : std::optional<FunctionId> { mir_verification.diagnostics.front().function });
        return result;
    }

    for (const auto &diagnostic : collect_monomorphized_mir(mir)) {
        result.diagnostics.push_back(
            located_diagnostic(diagnostic.message, diagnostic.span, diagnostic.related_origins));
    }
    if (!result.diagnostics.empty()) {
        error_stage("instance-collection");
        return result;
    }

    const auto concrete_verification = MirVerifier { }.verify(mir);
    for (const auto &diagnostic : concrete_verification.diagnostics) {
        result.diagnostics.push_back(
            located_diagnostic(diagnostic.message, diagnostic.span, diagnostic.related_origins));
    }
    const auto concrete_analysis = verify_mir_analysis(mir, true);
    for (const auto &diagnostic : concrete_analysis.diagnostics)
        result.diagnostics.push_back(
            located_diagnostic(diagnostic.message, diagnostic.span, diagnostic.related_origins));
    if (!result.diagnostics.empty()) {
        error_stage("concrete-verification");
        return result;
    }

    analyze_mir_continuations(mir);

    const auto prepared_analysis = verify_mir_analysis(mir, true, true);
    for (const auto &diagnostic : prepared_analysis.diagnostics)
        result.diagnostics.push_back(
            located_diagnostic(diagnostic.message, diagnostic.span, diagnostic.related_origins));
    const auto analyzed_verification = MirVerifier { }.verify(mir);
    for (const auto &diagnostic : analyzed_verification.diagnostics) {
        result.diagnostics.push_back(
            located_diagnostic(diagnostic.message, diagnostic.span, diagnostic.related_origins));
    }
    if (!result.diagnostics.empty()) {
        error_stage("continuation-verification",
            analyzed_verification.diagnostics.empty()
                ? std::nullopt
                : std::optional<FunctionId> { analyzed_verification.diagnostics.front().function });
        return result;
    }

    emit_stage(MirDumpStage::Verified);

    auto backend = LlvmBackend { mir, options.target_triple, options.opt_level };
    const auto llvm = backend.lower();
    for (const auto &diagnostic : llvm.diagnostics) {
        result.diagnostics.push_back(error(diagnostic, root));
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

    const auto triple = selected_target(options);
    const auto current_directory = std::filesystem::current_path(ec);
    if (ec) {
        result.diagnostics.push_back(error("cannot determine current directory: " + ec.message()));
        return result;
    }
    const auto target_root = options.target_directory.empty()
        ? current_directory / "target"
        : (options.target_directory.is_absolute() ? options.target_directory
                                                   : current_directory / options.target_directory);
    const auto target_directory = target_root / target_directory_name(triple)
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
        runtime_source_path = runtime_source();
        if (!runtime_source_path.has_value()) {
            result.diagnostics.push_back(
                error("cannot locate the ryo executable for runtime source lookup"));
            return result;
        }
        if (!std::filesystem::exists(*runtime_source_path, ec) || ec) {
            result.diagnostics.push_back(
                error("runtime source does not exist: " + runtime_source_path->string(),
                    *runtime_source_path));
            return result;
        }
        runtime = target_directory / "runtime.o";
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
        runtime_command.insert(
            runtime_command.begin() + 1, "--sysroot=" + options.sysroot.string());
    }
    if (const auto diagnostic = run_clang(
            std::move(runtime_command), target_directory / "runtime.stderr", "runtime compilation");
        diagnostic.has_value()) {
        result.diagnostics.push_back(error(*diagnostic, *runtime));
        return result;
    }
    const auto output = options.output.empty()
        ? default_executable_path(entry_directory, target_directory)
        : options.output;
    if (!output.parent_path().empty()
        && !std::filesystem::create_directories(output.parent_path(), ec) && ec) {
        result.diagnostics.push_back(
            error("cannot create executable directory: " + ec.message(), output.parent_path()));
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
        link_command.insert(link_command.begin() + 1, "--sysroot=" + options.sysroot.string());
    }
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
