#include <ryo/compiler/diagnostics.hpp>

#include <algorithm>
#include <cassert>
#include <format>
#include <iomanip>
#include <string_view>

namespace ryo::compiler {

namespace {

std::string quoted_target(
    const DiagnosticRecord &record, const std::shared_ptr<const std::string> &source)
{
    std::string target;
    if (source) {
        const auto begin = std::min(record.span.begin_offset, source->size());
        const auto end = std::min(std::max(record.span.end_offset, begin), source->size());
        bool pending_space = false;
        for (const auto character : std::string_view(*source).substr(begin, end - begin)) {
            if (character == ' ' || character == '\t' || character == '\r' || character == '\n') {
                pending_space = !target.empty();
            } else {
                if (pending_space)
                    target.push_back(' ');
                target.push_back(character);
                pending_space = false;
            }
        }
    }
    if (target.empty())
        target = "this expression";
    std::string escaped;
    for (const auto character : target) {
        if (character == '\\' || character == '"')
            escaped.push_back('\\');
        escaped.push_back(character);
    }
    return std::format("\"{}\"", escaped);
}

std::string render_diagnostic_message(
    const DiagnosticRecord &record, const std::shared_ptr<const std::string> &source)
{
    switch (*record.code) {
    case DiagnosticCode::AssignmentTargetNotLocation:
        return std::format(
            "cannot assign to {}: it is not an assignable location", quoted_target(record, source));
    case DiagnosticCode::AssignmentTargetDeclaredConst:
        return std::format("cannot assign to \"{}\": it is declared const",
            record.arguments.binding_name.value_or("this binding"));
    case DiagnosticCode::AssignmentTargetReadOnly:
        return std::format("cannot assign to {}: it is read-only", quoted_target(record, source));
    }
    return { };
}

} // namespace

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

void print_diagnostic(std::ostream &stream, const Diagnostic &diagnostic)
{
    if (!diagnostic.file.empty()) {
        stream << diagnostic.file.string();
        if (diagnostic.line != 0) {
            stream << ':' << diagnostic.line << ':' << diagnostic.column;
        }
        stream << ": ";
    }
    if (diagnostic.severity == DiagnosticSeverity::Note)
        stream << "note: ";
    stream << diagnostic.message << '\n';
    if (diagnostic.source && diagnostic.span.has_value()) {

        const auto &source = *diagnostic.source;
        const auto offset = std::min(diagnostic.span->begin_offset, source.size());
        const auto line_start = offset == 0 ? std::string::npos : source.rfind('\n', offset - 1);
        const auto line_begin = line_start == std::string::npos ? 0 : line_start + 1;
        const auto line_end = source.find('\n', offset);
        const auto line_limit = line_end == std::string::npos ? source.size() : line_end;
        const auto line_text = source.substr(line_begin, line_limit - line_begin);
        const auto width = std::to_string(diagnostic.line).size();
        const auto caret_column = offset - line_begin;
        const auto end = std::min(diagnostic.span->end_offset, line_limit);
        const auto caret_width = std::max<std::size_t>(1, end > offset ? end - offset : 1);
        stream << std::string(width, ' ') << " |\n"
               << std::setw(static_cast<int>(width)) << diagnostic.line << " | " << line_text
               << '\n'
               << std::string(width, ' ') << " | " << std::string(caret_column, ' ')
               << std::string(caret_width, '^') << '\n';
    }
    for (const auto &note : diagnostic.notes)
        print_diagnostic(stream, note);
}

DiagnosticRecord::DiagnosticRecord(
    std::size_t file, SourceSpan location, std::string text, std::vector<SourceSpan> related)
    : span(location)
    , message(std::move(text))
    , related_origins(std::move(related))
{
    span.file_index = file;
}

DiagnosticRecord::DiagnosticRecord(std::size_t file, SourceSpan location,
    DiagnosticCode source_code, DiagnosticArguments source_arguments)
    : span(location)
    , code(source_code)
    , arguments(std::move(source_arguments))
{
    span.file_index = file;
}

DiagnosticRecord::DiagnosticRecord(std::uint32_t function_id, std::optional<std::uint32_t> block_id,
    SourceSpan location, std::string text, std::vector<SourceSpan> related)
    : span(location)
    , message(std::move(text))
    , related_origins(std::move(related))
    , phase(DiagnosticPhase::MIR)
    , function(function_id)
    , block(block_id)
{
}

DiagnosticRecord::DiagnosticRecord(std::size_t source_line, std::size_t source_column,
    std::string text, DiagnosticPhase source_phase)
    : message(std::move(text))
    , phase(source_phase)
    , line(source_line)
    , column(source_column)
{
}

DiagnosticRecord::DiagnosticRecord(DiagnosticPhase source_phase, std::string text)
    : message(std::move(text))
    , phase(source_phase)
{
}

DiagnosticRecord::DiagnosticRecord(
    DiagnosticPhase source_phase, SourceSpan location, std::string text)
    : span(location)
    , message(std::move(text))
    , phase(source_phase)
{
}

Diagnostic locate_diagnostic(const DiagnosticRecord &record,
    std::span<const std::filesystem::path> files,
    std::span<const std::shared_ptr<const std::string>> sources,
    const std::filesystem::path &fallback)
{
    const auto attach = [&](const DiagnosticRecord &entry) -> Diagnostic {
        const auto index = entry.span.file_index;
        auto result = attach_source(entry, index < files.size() ? files[index] : fallback,
            index < sources.size() ? sources[index] : nullptr);
        for (const auto &origin : entry.related_origins) {
            DiagnosticRecord note(entry.phase, origin, "the same requirement also originates here");
            note.severity = DiagnosticSeverity::Note;
            result.notes.push_back(attach_source(note,
                origin.file_index < files.size() ? files[origin.file_index] : fallback,
                origin.file_index < sources.size() ? sources[origin.file_index] : nullptr));
        }
        return result;
    };
    return attach(record);
}

Diagnostic attach_source(const DiagnosticRecord &record, std::filesystem::path file,
    std::shared_ptr<const std::string> source)
{
    Diagnostic result;
    result.file = std::move(file);
    result.message = record.code ? render_diagnostic_message(record, source) : record.message;
    result.phase = record.phase;
    result.severity = record.severity;
    result.source = std::move(source);
    result.line = record.line;
    result.column = record.column;
    if (record.line != 0 && result.source) {
        // Lexical positions are one-based byte columns, just like source spans.
        std::size_t offset = 0;
        for (std::size_t line = 1; line < record.line; ++line) {
            const auto end = result.source->find('\n', offset);
            if (end == std::string::npos) {
                offset = result.source->size();
                break;
            }
            offset = end + 1;
        }
        offset = std::min(result.source->size(), offset + (record.column ? record.column - 1 : 0));
        result.span = SourceSpan { record.span.file_index, offset, offset + 1 };
    } else if (result.source) {
        result.span = record.span;
    }
    set_source_location(result);
    for (const auto &note : record.notes)
        result.notes.push_back(attach_source(note, result.file, result.source));
    return result;
}

void DiagnosticEngine::rollback(size_type checkpoint)
{
    assert(checkpoint <= diagnostics_.size());
    diagnostics_.erase(diagnostics_.begin() + static_cast<long>(checkpoint), diagnostics_.end());
}

void DiagnosticEngine::emit(std::size_t file_index, SourceSpan span, std::string message)
{
    diagnostics_.emplace_back(file_index, span, std::move(message));
}

void DiagnosticEngine::emit(
    std::size_t file_index, SourceSpan span, DiagnosticCode code, DiagnosticArguments arguments)
{
    diagnostics_.emplace_back(file_index, span, code, std::move(arguments));
}

} // namespace ryo::compiler
