#pragma once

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

struct LexDiagnostic {
    std::size_t line;
    std::size_t column;
    std::string message;
};

struct LexResult {
    std::vector<Token> tokens;
    std::vector<LexDiagnostic> diagnostics;
};

class Lexer {
public:
    [[nodiscard]] static LexResult lex(std::string_view source);
};

} // namespace ryo::compiler
