#include <ryo/compiler/lexer.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <optional>
#include <string>
#include <string_view>

namespace ryo::compiler {
namespace {

[[nodiscard]] int hex_digit(char value)
{
    if (value >= '0' && value <= '9')
        return value - '0';
    if (value >= 'a' && value <= 'f')
        return value - 'a' + 10;
    if (value >= 'A' && value <= 'F')
        return value - 'A' + 10;
    return -1;
}

[[nodiscard]] std::optional<char> escape_byte(std::string_view text)
{
    switch (text.front()) {
    case '\"':
        return '\"';
    case '\\':
        return '\\';
    case 'n':
        return '\n';
    case 'r':
        return '\r';
    case 't':
        return '\t';
    case '0':
        return '\0';
    case 'x':
        if (text.size() >= 3 && hex_digit(text[1]) >= 0 && hex_digit(text[2]) >= 0)
            return static_cast<char>((hex_digit(text[1]) << 4) | hex_digit(text[2]));
        return std::nullopt;
    default:
        return std::nullopt;
    }
}

struct CharacterValue {
    std::optional<std::uint32_t> value;
    std::string_view error;
};

[[nodiscard]] CharacterValue character_value(std::uint32_t value)
{
    if (value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff))
        return { std::nullopt, "character literal requires a Unicode scalar value" };
    return { value, { } };
}

[[nodiscard]] CharacterValue decode_character_escape(std::string_view text)
{
    if (text.size() < 2)
        return { std::nullopt, "incomplete character escape" };
    const auto escape = text[1];
    if (escape == 'x' || escape == 'u' || escape == 'U') {
        const auto digits = escape == 'x' ? 2U : escape == 'u' ? 4U : 8U;
        if (text.size() != digits + 2)
            return { std::nullopt,
                "character escape has an incorrect number of hexadecimal digits" };
        std::uint32_t value = 0;
        for (const auto digit : text.substr(2)) {
            const auto hex = hex_digit(digit);
            if (hex < 0)
                return { std::nullopt, "invalid hexadecimal digit in character escape" };
            value = (value << 4) | static_cast<unsigned>(hex);
        }
        return character_value(value);
    }
    if (text.size() != 2)
        return { std::nullopt, "character literal must contain exactly one Unicode scalar value" };
    if (escape == '\'')
        return character_value('\'');
    if (const auto byte = escape_byte(text.substr(1)))
        return character_value(static_cast<unsigned char>(*byte));
    return { std::nullopt, "unsupported character escape" };
}

[[nodiscard]] CharacterValue decode_character(std::string_view text)
{
    constexpr std::string_view count_error
        = "character literal must contain exactly one Unicode scalar value";
    if (text.empty())
        return { std::nullopt, count_error };
    if (text.front() == '\\')
        return decode_character_escape(text);
    const auto first = static_cast<unsigned char>(text.front());
    if (first < 0x80)
        return text.size() == 1 ? character_value(first)
                                : CharacterValue { std::nullopt, count_error };
    const unsigned length = first >= 0xc2 && first <= 0xdf ? 2
        : first >= 0xe0 && first <= 0xef                   ? 3
        : first >= 0xf0 && first <= 0xf4                   ? 4
                                                           : 0;
    if (length == 0 || text.size() < length)
        return { std::nullopt, "invalid UTF-8 in character literal" };
    std::uint32_t value = first & (0x7f >> length);
    for (unsigned i = 1; i < length; ++i) {
        const auto byte = static_cast<unsigned char>(text[i]);
        if ((byte & 0xc0) != 0x80)
            return { std::nullopt, "invalid UTF-8 in character literal" };
        value = (value << 6) | (byte & 0x3f);
    }
    const auto minimum = length == 2 ? 0x80U : length == 3 ? 0x800U : 0x10000U;
    if (value < minimum)
        return { std::nullopt, "invalid UTF-8 in character literal" };
    if (text.size() != length)
        return { std::nullopt, count_error };
    return character_value(value);
}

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
        "import",
        "as",
        "from",
        "pub",
        "align",
        "type",
        "struct",
        "enum",
        "interface",
        "instance",
        "for",
        "func",
        "effect",
        "error",
        "catch",
        "uses",
        "control",
        "resume",
        "extern",
        "if",
        "else",
        "while",
        "break",
        "continue",
        "switch",
        "case",
        "return",
        "noreturn",
        "suspend",
        "void",
        "unknown",
        "is",
        "defer",
        "const",
        "var",
        "let",
        "true",
        "false",
        "nil",
        "mut",
        "Self",
    };
    return std::ranges::find(keywords, value) != keywords.end();
}

} // namespace

LexResult Lexer::lex(std::string_view source)
{
    LexResult result;
    // Most source characters belong to a token. Reserving from the input
    // size avoids repeated growth and relocation of Token's owned spellings
    // on large modules while keeping the estimate small for tiny files.
    result.tokens.reserve(source.size() / 3 + 8);
    std::size_t position = 0;
    std::size_t line = 1;
    std::size_t column = 1;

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
            token_line, token_column, start, position, { } });
    };

    while (position < source.size()) {
        const char character = source[position];
        if (character == ' ' || character == '\t' || character == '\r') {
            advance(character);
            continue;
        }
        if (character == '\n') {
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
                if (source[position] == '*' && position + 1 < source.size()
                    && source[position + 1] == '/') {
                    advance('*');
                    advance('/');
                    closed = true;
                    break;
                }
                advance(source[position]);
            }
            if (!closed) {
                result.diagnostics.emplace_back(
                    comment_line, comment_column, "unterminated block comment");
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
            unsigned base = 10;
            if (character == '0' && position + 1 < source.size()
                && (source[position + 1] == 'x' || source[position + 1] == 'b')) {
                base = source[position + 1] == 'x' ? 16U : 2U;
                advance(character);
                advance(source[position]);
            }
            const auto digit = [&](std::size_t offset) {
                if (offset >= source.size())
                    return false;
                const auto c = static_cast<unsigned char>(source[offset]);
                return base == 16 ? std::isxdigit(c) != 0
                    : base == 2   ? c == '0' || c == '1'
                                  : std::isdigit(c) != 0;
            };
            const auto scan_digits = [&] {
                bool found_digit = false;
                while (position < source.size()) {
                    if (digit(position)) {
                        found_digit = true;
                        advance(source[position]);
                    } else if (source[position] == '_') {
                        advance(source[position]);
                    } else {
                        break;
                    }
                }
                return found_digit;
            };
            if (!scan_digits())
                result.diagnostics.emplace_back(
                    token_line, token_column, "numeric literal requires a digit");
            bool floating = false;
            if (base != 2 && position < source.size() && source[position] == '.'
                && digit(position + 1)) {
                floating = true;
                advance(source[position]);
                scan_digits();
            }
            const bool exponent = position < source.size()
                && (base == 16
                        ? source[position] == 'p' || source[position] == 'P'
                        : base == 10 && (source[position] == 'e' || source[position] == 'E'));
            if (exponent) {
                floating = true;
                advance(source[position]);
                if (position < source.size()
                    && (source[position] == '+' || source[position] == '-'))
                    advance(source[position]);
                if (!scan_digits())
                    result.diagnostics.emplace_back(
                        token_line, token_column, "floating-point exponent requires a digit");
            } else if (floating && base == 16) {
                result.diagnostics.emplace_back(token_line, token_column,
                    "hexadecimal floating-point literal requires a binary exponent");
            }
            if (position < source.size() && is_identifier_part(source[position])) {
                result.diagnostics.emplace_back(
                    token_line, token_column, "invalid numeric literal digit or suffix");
                while (position < source.size() && is_identifier_part(source[position]))
                    advance(source[position]);
            }
            emit(floating ? TokenKind::Floating : TokenKind::Integer, start, token_line,
                token_column);
            continue;
        }

        if (character == '\'') {
            const auto start = position;
            const auto token_line = line;
            const auto token_column = column;
            advance(character);
            const auto contents = position;
            while (position < source.size() && source[position] != '\'' && source[position] != '\n'
                && source[position] != '\r') {
                const bool escape = source[position] == '\\';
                advance(source[position]);
                if (escape && position < source.size() && source[position] != '\n'
                    && source[position] != '\r')
                    advance(source[position]);
            }
            if (position == source.size() || source[position] != '\'') {
                result.diagnostics.emplace_back(
                    token_line, token_column, "unterminated character literal");
                continue;
            }
            const auto decoded = decode_character(source.substr(contents, position - contents));
            advance(source[position]);
            if (!decoded.value) {
                result.diagnostics.emplace_back(
                    token_line, token_column, std::string(decoded.error));
                continue;
            }
            emit(TokenKind::Character, start, token_line, token_column);
            result.tokens.back().decoded_character = *decoded.value;
            continue;
        }

        if (character == '"') {
            const auto token_line = line;
            const auto token_column = column;
            const auto start = position;
            std::string decoded;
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
                    const auto byte = escape_byte(source.substr(position));
                    if (!byte) {
                        result.diagnostics.emplace_back(line, column,
                            escaped == 'x' ? "hexadecimal string escape requires two digits"
                                           : "unsupported string escape");
                    } else {
                        decoded.push_back(*byte);
                        if (escaped == 'x') {
                            advance(source[position]);
                            advance(source[position]);
                        }
                    }
                    advance(source[position]);
                    continue;
                }
                decoded.push_back(current);
                advance(current);
            }
            if (!closed) {
                result.diagnostics.emplace_back(
                    token_line, token_column, "unterminated string literal");
            } else {
                emit(TokenKind::String, start, token_line, token_column);
                result.tokens.back().decoded_string = std::move(decoded);
            }
            continue;
        }

        const auto token_line = line;
        const auto token_column = column;
        const auto start = position;
        const auto two_character
            = position + 1 < source.size() ? source.substr(position, 2) : std::string_view { };
        constexpr std::array two_character_operators {
            std::string_view { "|>" },
            std::string_view { "->" },
            std::string_view { ".." },
            std::string_view { "+=" },
            std::string_view { "-=" },
            std::string_view { "*=" },
            std::string_view { "/=" },
            std::string_view { "%=" },
            std::string_view { "&=" },
            std::string_view { "|=" },
            std::string_view { "^=" },
            std::string_view { ":=" },
            std::string_view { "==" },
            std::string_view { "!=" },
            std::string_view { "<=" },
            std::string_view { ">=" },
            std::string_view { "&&" },
            std::string_view { "||" },
            std::string_view { "<<" },
            std::string_view { ">>" },
            std::string_view { "=>" },
        };
        if (source.substr(position).starts_with("...") || source.substr(position).starts_with("<<=")
            || source.substr(position).starts_with(">>=")) {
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
        constexpr std::string_view operators = "*!<>=+-/%&|^~";
        constexpr std::string_view delimiters = "(){}[],;:.@";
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

        result.diagnostics.emplace_back(token_line, token_column, "invalid character in source");
        advance(character);
    }

    result.tokens.push_back(
        Token { TokenKind::EndOfFile, { }, line, column, position, position, { } });
    return result;
}

} // namespace ryo::compiler
