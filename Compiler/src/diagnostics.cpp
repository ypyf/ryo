#include <ryo/compiler/diagnostics.hpp>

#include <algorithm>
#include <cassert>
#include <iomanip>

namespace ryo::compiler {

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
    const auto attach = [&](const DiagnosticRecord &entry) {
        const auto index = entry.span.file_index;
        return attach_source(entry, index < files.size() ? files[index] : fallback,
            index < sources.size() ? sources[index] : nullptr);
    };
    auto result = attach(record);
    for (const auto &origin : record.related_origins) {
        DiagnosticRecord note(record.phase, origin, "the same requirement also originates here");
        note.severity = DiagnosticSeverity::Note;
        result.notes.push_back(attach(note));
    }
    return result;
}

Diagnostic attach_source(const DiagnosticRecord &record, std::filesystem::path file,
    std::shared_ptr<const std::string> source)
{
    Diagnostic result;
    result.file = std::move(file);
    result.message = record.message;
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

} // namespace ryo::compiler
