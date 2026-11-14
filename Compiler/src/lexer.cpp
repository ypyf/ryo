#include <ryo/compiler/lexer.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <optional>
#include <string>
#include <string_view>

namespace ryo::compiler {
namespace {

[[nodiscard]] bool is_identifier_start(char character)
{
    return std::isalpha(static_cast<unsigned char>(character)) != 0 || character == '_';
}

[[nodiscard]] bool is_identifier_part(char character)
{
    return std::isalnum(static_cast<unsigned char>(character)) != 0 || character == '_';
}

[[nodiscard]] bool is_keyword(std::string_view value)
{
    constexpr std::array keywords {
        "package",
        "private",
        "type",
        "struct",
        "enum",
        "interface",
        "func",
        "if",
        "else",
        "while",
        "break",
        "continue",
        "switch",
        "case",
        "return",
        "new",
        "drop",
        "addr",
        "true",
        "false",
        "int",
        "bool",
        "string",
        "u8",
        "panic",
        "mut",
    };
    return std::ranges::find(keywords, value) != keywords.end();
}

[[nodiscard]] bool inserts_semicolon(const Token &token)
{
    if (token.kind == TokenKind::Identifier || token.kind == TokenKind::Integer
        || token.kind == TokenKind::String || token.kind == TokenKind::Semicolon) {
        return true;
    }
    if (token.kind == TokenKind::Keyword
        && (token.lexeme == "true" || token.lexeme == "false" || token.lexeme == "return"
            || token.lexeme == "break" || token.lexeme == "continue"
            || token.lexeme == "int" || token.lexeme == "bool" || token.lexeme == "string"
            || token.lexeme == "u8")) {
        return true;
    }
    return token.kind == TokenKind::Delimiter
        && (token.lexeme == ")" || token.lexeme == "]" || token.lexeme == "}");
}

} // namespace

LexResult Lexer::lex(std::string_view source) const
{
    LexResult result;
    std::size_t position = 0;
    std::size_t line = 1;
    std::size_t column = 1;
    std::optional<Token> previous;

    const auto advance = [&](char character) {
        if (character == '\n') {
            ++line;
            column = 1;
        } else {
            ++column;
        }
        ++position;
    };

    const auto emit = [&](TokenKind kind, std::size_t start, std::size_t token_line,
                          std::size_t token_column) {
        result.tokens.push_back(Token { kind, std::string(source.substr(start, position - start)),
            token_line, token_column, start, position });
        previous = result.tokens.back();
    };

    const auto add_semicolon = [&] {
        result.tokens.push_back(Token { TokenKind::Semicolon, ";", line, column, position, position });
        previous = result.tokens.back();
    };

    while (position < source.size()) {
        const char character = source[position];
        if (character == ' ' || character == '\t' || character == '\r') {
            advance(character);
            continue;
        }
        if (character == '\n') {
            if (previous.has_value() && inserts_semicolon(*previous)
                && (result.tokens.empty() || result.tokens.back().kind != TokenKind::Semicolon)) {
                add_semicolon();
            }
            advance(character);
            continue;
        }
        if (character == '/' && position + 1 < source.size() && source[position + 1] == '/') {
            advance('/');
            advance('/');
            while (position < source.size() && source[position] != '\n') {
                advance(source[position]);
            }
            continue;
        }
        if (character == '/' && position + 1 < source.size() && source[position + 1] == '*') {
            const auto comment_line = line;
            const auto comment_column = column;
            advance('/');
            advance('*');
            bool closed = false;
            while (position < source.size()) {
                if (source[position] == '*' && position + 1 < source.size() && source[position + 1] == '/') {
                    advance('*');
                    advance('/');
                    closed = true;
                    break;
                }
                advance(source[position]);
            }
            if (!closed) {
                result.diagnostics.push_back(
                    { comment_line, comment_column, "unterminated block comment" });
            }
            continue;
        }
        if (is_identifier_start(character)) {
            const auto start = position;
            const auto token_line = line;
            const auto token_column = column;
            do {
                advance(source[position]);
            } while (position < source.size() && is_identifier_part(source[position]));
            const auto value = source.substr(start, position - start);
            emit(is_keyword(value) ? TokenKind::Keyword : TokenKind::Identifier, start, token_line,
                token_column);
            continue;
        }
        if (std::isdigit(static_cast<unsigned char>(character)) != 0) {
            const auto start = position;
            const auto token_line = line;
            const auto token_column = column;
            do {
                advance(source[position]);
            } while (position < source.size()
                && std::isdigit(static_cast<unsigned char>(source[position])) != 0);
            emit(TokenKind::Integer, start, token_line, token_column);
            continue;
        }

        if (character == '"') {
            const auto token_line = line;
            const auto token_column = column;
            const auto start = position;
            advance('"');
            bool closed = false;
            while (position < source.size()) {
                const char current = source[position];
                if (current == '"') {
                    advance(current);
                    closed = true;
                    break;
                }
                if (current == '\n' || current == '\r') {
                    break;
                }
                if (current == '\\') {
                    advance(current);
                    if (position == source.size()) {
                        break;
                    }
                    const char escaped = source[position];
                    if (escaped != '"' && escaped != '\\' && escaped != 'n' && escaped != 'r'
                        && escaped != 't' && escaped != '0') {
                        result.diagnostics.push_back({ line, column, "unsupported string escape" });
                    }
                    advance(escaped);
                    continue;
                }
                advance(current);
            }
            if (!closed) {
                result.diagnostics.push_back({ token_line, token_column,
                    "unterminated string literal" });
            } else {
                emit(TokenKind::String, start, token_line, token_column);
            }
            continue;
        }

        const auto token_line = line;
        const auto token_column = column;
        const auto start = position;
        const auto two_character = position + 1 < source.size()
            ? source.substr(position, 2)
            : std::string_view { };
        constexpr std::array two_character_operators {
            std::string_view { ":=" },
            std::string_view { "==" },
            std::string_view { "!=" },
            std::string_view { "<=" },
            std::string_view { ">=" },
            std::string_view { "&&" },
            std::string_view { "||" },
        };
        if (source.substr(position).starts_with("...")) {
            advance(source[position]);
            advance(source[position]);
            advance(source[position]);
            emit(TokenKind::Operator, start, token_line, token_column);
            continue;
        }
        if (std::ranges::find(two_character_operators, two_character)
            != two_character_operators.end()) {
            advance(source[position]);
            advance(source[position]);
            emit(TokenKind::Operator, start, token_line, token_column);
            continue;
        }
        if (character == '&' && source.substr(position).starts_with("&mut")
            && (position + 4 == source.size() || !is_identifier_part(source[position + 4]))) {
            advance('&');
            advance('m');
            advance('u');
            advance('t');
            emit(TokenKind::Operator, start, token_line, token_column);
            continue;
        }
        constexpr std::string_view operators = "&*!<>=+-";
        constexpr std::string_view delimiters = "(){}[],;:.";
        if (operators.find(character) != std::string_view::npos) {
            advance(character);
            emit(TokenKind::Operator, start, token_line, token_column);
            continue;
        }
        if (delimiters.find(character) != std::string_view::npos) {
            advance(character);
            emit(character == ';' ? TokenKind::Semicolon : TokenKind::Delimiter, start, token_line,
                token_column);
            continue;
        }

        result.diagnostics.push_back(
            { token_line, token_column, "invalid character in source" });
        advance(character);
    }

    if (previous.has_value() && inserts_semicolon(*previous)
        && (result.tokens.empty() || result.tokens.back().kind != TokenKind::Semicolon)) {
        add_semicolon();
    }
    result.tokens.push_back(Token { TokenKind::EndOfFile, { }, line, column, position, position });
    return result;
}

} // namespace ryo::compiler
