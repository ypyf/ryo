#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <ryo/compiler/source_location.hpp>

namespace ryo::compiler {

enum class DiagnosticPhase { Driver, Lexer, Parser, Semantic, HIR, MIR, Backend };
enum class DiagnosticSeverity { Error, Note };
enum class DiagnosticCode {
    AssignmentTargetNotLocation,
    AssignmentTargetDeclaredConst,
    AssignmentTargetReadOnly,
};

struct DiagnosticArguments {
    std::optional<std::string> binding_name;
};

struct Diagnostic {
    std::filesystem::path file;
    std::size_t line = 0;
    std::size_t column = 0;
    std::string message;
    std::shared_ptr<const std::string> source;
    std::optional<SourceSpan> span;
    std::vector<Diagnostic> notes;
    DiagnosticPhase phase = DiagnosticPhase::Driver;
    DiagnosticSeverity severity = DiagnosticSeverity::Error;
};

void set_source_location(Diagnostic &diagnostic);
void print_diagnostic(std::ostream &stream, const Diagnostic &diagnostic);

// Phase-independent payload. IR identifiers are opaque context for error dumps;
// this module has no dependency on AST, HIR, MIR, or LLVM representations.
struct DiagnosticRecord {
    SourceSpan span;
    std::string message;
    std::optional<DiagnosticCode> code;
    DiagnosticArguments arguments;
    std::vector<SourceSpan> related_origins;
    std::vector<DiagnosticRecord> notes;
    DiagnosticPhase phase = DiagnosticPhase::Semantic;
    DiagnosticSeverity severity = DiagnosticSeverity::Error;
    std::size_t line = 0;
    std::size_t column = 0;
    std::uint32_t function = 0;
    std::optional<std::uint32_t> block;

    DiagnosticRecord(std::size_t file, SourceSpan location, std::string text,
        std::vector<SourceSpan> related = { });
    DiagnosticRecord(std::size_t file, SourceSpan location, DiagnosticCode code,
        DiagnosticArguments arguments = { });
    DiagnosticRecord(std::uint32_t function_id, std::optional<std::uint32_t> block_id,
        SourceSpan location, std::string text, std::vector<SourceSpan> related = { });
    DiagnosticRecord(std::size_t source_line, std::size_t source_column, std::string text,
        DiagnosticPhase phase = DiagnosticPhase::Lexer);
    DiagnosticRecord(DiagnosticPhase source_phase, std::string text);
    DiagnosticRecord(DiagnosticPhase source_phase, SourceSpan location, std::string text);
};

[[nodiscard]] Diagnostic attach_source(const DiagnosticRecord &record, std::filesystem::path file,
    std::shared_ptr<const std::string> source);

[[nodiscard]] Diagnostic locate_diagnostic(const DiagnosticRecord &record,
    std::span<const std::filesystem::path> files,
    std::span<const std::shared_ptr<const std::string>> sources,
    const std::filesystem::path &fallback);

class DiagnosticEngine {
public:
    using size_type = std::vector<DiagnosticRecord>::size_type;

    [[nodiscard]] bool empty() const { return diagnostics_.empty(); }
    [[nodiscard]] size_type size() const { return diagnostics_.size(); }
    [[nodiscard]] size_type checkpoint() const { return diagnostics_.size(); }
    [[nodiscard]] bool changed_since(size_type checkpoint) const
    {
        return diagnostics_.size() != checkpoint;
    }

    void emit(std::size_t file_index, SourceSpan span, std::string message);
    void emit(std::size_t file_index, SourceSpan span, DiagnosticCode code,
        DiagnosticArguments arguments = { });
    void push_back(DiagnosticRecord diagnostic) { diagnostics_.push_back(std::move(diagnostic)); }
    [[nodiscard]] DiagnosticRecord &back() { return diagnostics_.back(); }
    void rollback(size_type checkpoint);
    void restore(const DiagnosticEngine &snapshot) { diagnostics_ = snapshot.diagnostics_; }
    [[nodiscard]] DiagnosticEngine snapshot() const { return *this; }
    [[nodiscard]] std::vector<DiagnosticRecord> take() { return std::move(diagnostics_); }

    DiagnosticEngine &operator=(std::vector<DiagnosticRecord> diagnostics)
    {
        diagnostics_ = std::move(diagnostics);
        return *this;
    }

private:
    std::vector<DiagnosticRecord> diagnostics_;
};

} // namespace ryo::compiler
