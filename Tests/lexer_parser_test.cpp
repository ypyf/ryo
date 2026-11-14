#include <ryo/compiler/lexer.hpp>
#include <ryo/compiler/parser.hpp>

#include <doctest/doctest.h>

TEST_CASE("lexer records source positions")
{
    const auto result = ryo::compiler::Lexer { }.lex("package main\nfunc main() {}\n");

    CHECK(result.diagnostics.empty());
    REQUIRE(result.tokens.size() > 3);
    CHECK(result.tokens.front().line == 1);
    CHECK(result.tokens.front().column == 1);
    CHECK(result.tokens[3].line == 2);
    CHECK(result.tokens[3].column == 1);
}

TEST_CASE("parser preserves expression spans")
{
    const auto lexed = ryo::compiler::Lexer { }.lex(
        "package main\nfunc main() {\n    value := 1\n}\n");
    REQUIRE(lexed.diagnostics.empty());
    const auto parsed = ryo::compiler::parse(lexed.tokens);

    REQUIRE(parsed.diagnostics.empty());
    REQUIRE(parsed.source.has_value());
    const auto &function = std::get<ryo::compiler::FuncDecl>(
        parsed.source->declarations.front().value);
    REQUIRE(function.body.size() == 1);
    CHECK(function.body.front()->span.begin_offset > 0);
    CHECK(function.body.front()->expression->span.begin_offset
        < function.body.front()->expression->span.end_offset);
}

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

TEST_CASE("parser accepts optional receiver names and Copy type constraints")
{
    const auto lexed = ryo::compiler::Lexer { }.lex(
        "package main\n"
        "type Maybe[T: Copy] enum { None; Some(T) }\n"
        "type Point struct { x int }\n"
        "func (Point) Copy() {}\n"
        "func main() {}\n");
    REQUIRE(lexed.diagnostics.empty());
    const auto parsed = ryo::compiler::parse(lexed.tokens);

    REQUIRE(parsed.diagnostics.empty());
    REQUIRE(parsed.source.has_value());
    const auto &generic = std::get<ryo::compiler::TypeDecl>(
        parsed.source->declarations[0].value);
    REQUIRE(generic.parameters.size() == 1);
    REQUIRE(generic.parameter_constraints.size() == 1);
    CHECK(generic.parameter_constraints.front().has_value());
    CHECK(generic.parameter_constraints.front()->name == "Copy");
    const auto &marker = std::get<ryo::compiler::FuncDecl>(
        parsed.source->declarations[2].value);
    REQUIRE(marker.receiver.has_value());
    CHECK(marker.receiver->name == "self");
    CHECK(marker.receiver->type.name == "Point");
}
