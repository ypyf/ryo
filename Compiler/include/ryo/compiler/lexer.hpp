#pragma once

#include <ryo/compiler/diagnostics.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ryo::compiler {

enum class TokenKind {
    Identifier,
    Integer,
    Floating,
    Character,
    String,
    Keyword,
    Operator,
    Delimiter,
    Semicolon,
    EndOfFile,
};

struct Token {
    TokenKind kind;
    std::string lexeme;
    std::size_t line;
    std::size_t column;
    std::size_t begin_offset = 0;
    std::size_t end_offset = 0;
    std::string decoded_string; // String tokens carry decoded bytes, including embedded NULs.
    std::uint32_t decoded_character = 0;
};

struct LexResult {
    std::vector<Token> tokens;
    std::vector<DiagnosticRecord> diagnostics;
};

class Lexer {
public:
    [[nodiscard]] static LexResult lex(std::string_view source);
};

} // namespace ryo::compiler
