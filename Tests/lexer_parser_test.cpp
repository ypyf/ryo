#include <ryo/compiler/lexer.hpp>
#include <ryo/compiler/parser.hpp>

#include <doctest/doctest.h>

TEST_CASE("parser rejects a line break before a function body")
{
    const auto lexed = ryo::compiler::Lexer { }.lex(
        "package main\nfunc main()\n{}\n");
    REQUIRE(lexed.diagnostics.empty());
    const auto parsed = ryo::compiler::parse(lexed.tokens);

    CHECK_FALSE(parsed.diagnostics.empty());
}
TEST_CASE("parser requires a terminator between same-line block statements")
{
    const auto lexed = ryo::compiler::Lexer { }.lex(
        "package main\nfunc main() { if true {} value := 1 }\n");
    REQUIRE(lexed.diagnostics.empty());
    const auto parsed = ryo::compiler::parse(lexed.tokens);

    CHECK_FALSE(parsed.diagnostics.empty());
}

TEST_CASE("parser accepts a line break after the struct keyword")
{
    const auto lexed = ryo::compiler::Lexer { }.lex(
        "package main\ntype Item struct\n{ id int\n}\nfunc main() {}\n");
    REQUIRE(lexed.diagnostics.empty());
    const auto parsed = ryo::compiler::parse(lexed.tokens);

    CHECK(parsed.diagnostics.empty());
    CHECK(parsed.source.has_value());
}
TEST_CASE("parser accepts effect declarations, handlers, and resumable expressions")
{
    const auto lexed = ryo::compiler::Lexer { }.lex(R"(
package main
type Ask effect {
    value() i64
}
type Answer struct { number i64 }
handler (h Answer) {
    value() {
    return resume(h.number)
    }
}
func compute() i64 uses [Ask] { return Ask.value() + 1 }
func main() {
    result := handle compute() with { Answer{number: 41} }
    print(result)
}
)");
    REQUIRE(lexed.diagnostics.empty());
    const auto parsed = ryo::compiler::parse(lexed.tokens);
    CHECK(parsed.diagnostics.empty());
    CHECK(parsed.source.has_value());
}
