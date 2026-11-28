#include <ryo/compiler/lexer.hpp>
#include <ryo/compiler/parser.hpp>

#include <doctest/doctest.h>

#include <algorithm>

TEST_CASE("parser accepts a line break before a function body")
{
    const auto lexed = ryo::compiler::Lexer { }.lex("func main()\n{}\n");
    REQUIRE(lexed.diagnostics.empty());
    const auto parsed = ryo::compiler::parse(lexed.tokens);

    CHECK(parsed.diagnostics.empty());
}

TEST_CASE("lexer accepts decimal hexadecimal and binary integer literals")
{
    const auto lexed = ryo::compiler::Lexer { }.lex("var a = 10; var b = 0xff; var c = 0b1010;");
    REQUIRE(lexed.diagnostics.empty());
    CHECK(std::ranges::any_of(lexed.tokens,
        [](const auto &token) { return token.lexeme == "0xff"; }));
    CHECK(std::ranges::any_of(lexed.tokens,
        [](const auto &token) { return token.lexeme == "0b1010"; }));
}

TEST_CASE("parser accepts an inferred var declaration")
{
    const auto lexed = ryo::compiler::Lexer { }.lex("func main() { var value = 10; }");
    REQUIRE(lexed.diagnostics.empty());
    const auto parsed = ryo::compiler::parse(lexed.tokens);
    CHECK(parsed.diagnostics.empty());
}

TEST_CASE("parser accepts named and unnamed top-level test blocks")
{
    const auto lexed = ryo::compiler::Lexer { }.lex(R"(
test "arithmetic" { value := 1 + 1; }
test check_boolean { value := true; }
test { value := false; }
func main() {}
)");
    REQUIRE(lexed.diagnostics.empty());
    const auto parsed = ryo::compiler::parse(lexed.tokens);
    REQUIRE(parsed.diagnostics.empty());
    REQUIRE(parsed.source.has_value());
    CHECK(parsed.source->tests.size() == 3);
    CHECK(parsed.source->tests[0].name == "arithmetic");
    CHECK(parsed.source->tests[1].name == "check_boolean");
    CHECK_FALSE(parsed.source->tests[2].name.has_value());
}
TEST_CASE("parser does not require a terminator after a block statement")
{
    const auto lexed = ryo::compiler::Lexer { }.lex("func main() { if true {} value := 1; }\n");
    REQUIRE(lexed.diagnostics.empty());
    const auto parsed = ryo::compiler::parse(lexed.tokens);

    CHECK(parsed.diagnostics.empty());
}

TEST_CASE("condition blocks remain distinct from structure literals")
{
    const auto lexed = ryo::compiler::Lexer { }.lex(R"(
type Item struct { value i32 }
type Choice enum { Empty }
func inspect(left i32, right i32) {
    if left != right { return; }
    while left < right { return; }
    if Item{} == Item{} { return; }
    if Item{value: left}.value == right { return; }
    switch Choice.Empty { case Choice.Empty: return; }
}
)");
    REQUIRE(lexed.diagnostics.empty());
    const auto parsed = ryo::compiler::parse(lexed.tokens);
    CHECK(parsed.diagnostics.empty());
    CHECK(parsed.source.has_value());
}

TEST_CASE("parser accepts a line break after the struct keyword")
{
    const auto lexed
        = ryo::compiler::Lexer { }.lex("type Item struct\n{ id int }\nfunc main() {}\n");
    REQUIRE(lexed.diagnostics.empty());
    const auto parsed = ryo::compiler::parse(lexed.tokens);

    CHECK(parsed.diagnostics.empty());
    CHECK(parsed.source.has_value());
}

TEST_CASE("parser accepts effect declarations, handlers, and resumable expressions")
{
    const auto lexed = ryo::compiler::Lexer { }.lex(R"(
type Ask effect {
    value() i64;
    put(value i64,);
}
type Readable interface {
    Read(value i32,) string;
}
type Answer struct { number i64 }
handler (h Answer) {
    value() {
    return resume(h.number);
    }
}
func compute() i64 uses [Ask] {
    Ask.put(1,);
    return Ask.value() + 1;
}
func main() {
    result := compute() with {
        Answer{number: 41},
        Answer{number: 42},
    };
    print(result);
}
)");
    REQUIRE(lexed.diagnostics.empty());
    const auto parsed = ryo::compiler::parse(lexed.tokens);
    CHECK(parsed.diagnostics.empty());
    CHECK(parsed.source.has_value());
}

TEST_CASE("parser distinguishes slice types, indexing, and generic call arguments")
{
    const auto lexed = ryo::compiler::Lexer { }.lex(R"(
func first[T](values []T) T { return values[0]; }
func main() { first[[]i32](panic()); }
)");
    REQUIRE(lexed.diagnostics.empty());
    const auto parsed = ryo::compiler::parse(lexed.tokens);
    CHECK(parsed.diagnostics.empty());
    REQUIRE(parsed.source.has_value());
    REQUIRE(parsed.source->declarations.size() == 2);
}

TEST_CASE("parser accepts pointers to slices and indexing after a generic call")
{
    const auto lexed = ryo::compiler::Lexer { }.lex(R"(
func first[T](values []T) T { return values[0]; }
func read(values *[]i32) i32 { return (*values)[0]; }
func main() { values := first[[]i32](panic()); print(values[0]); }
)");
    REQUIRE(lexed.diagnostics.empty());
    const auto parsed = ryo::compiler::parse(lexed.tokens);
    CHECK(parsed.diagnostics.empty());
    CHECK(parsed.source.has_value());
}

TEST_CASE("parser accepts an optional trailing comma in function calls")
{
    const auto lexed = ryo::compiler::Lexer { }.lex(R"(
func add(left i32, right i32) i32 { return left + right; }
func main() { print(add(1, 2,)); }
)");
    REQUIRE(lexed.diagnostics.empty());
    const auto parsed = ryo::compiler::parse(lexed.tokens);
    CHECK(parsed.diagnostics.empty());
    CHECK(parsed.source.has_value());
}

TEST_CASE("parser represents explicit type construction as a call target")
{
    const auto lexed = ryo::compiler::Lexer { }.lex(R"(
func main() {
    value := i32(7);
    items := []i32(&value, usize(1));
}
)");
    REQUIRE(lexed.diagnostics.empty());
    const auto parsed = ryo::compiler::parse(lexed.tokens);
    CHECK(parsed.diagnostics.empty());
    REQUIRE(parsed.source.has_value());
    REQUIRE(parsed.source->declarations.size() == 1);
    const auto *function
        = std::get_if<ryo::compiler::FuncDecl>(&parsed.source->declarations.front().value);
    REQUIRE(function != nullptr);
    REQUIRE(function->body.size() == 2);

    const auto &named_conversion = *function->body[0]->expression;
    REQUIRE(named_conversion.kind == ryo::compiler::Expr::Kind::Call);
    REQUIRE(named_conversion.children.size() == 2);
    CHECK(named_conversion.children[0]->kind == ryo::compiler::Expr::Kind::Name);

    const auto &slice_construction = *function->body[1]->expression;
    REQUIRE(slice_construction.kind == ryo::compiler::Expr::Kind::Call);
    REQUIRE(slice_construction.children.size() == 3);
    const auto &constructor = *slice_construction.children.front();
    CHECK(constructor.kind == ryo::compiler::Expr::Kind::TypeConstructor);
    REQUIRE(constructor.type_expression.has_value());
    CHECK(constructor.type_expression->kind == ryo::compiler::TypeExpr::Kind::Slice);
}

TEST_CASE("parser accepts nil as a null pointer literal")
{
    const auto lexed = ryo::compiler::Lexer { }.lex(R"(
func main() {
    var value *i32 = nil;
}
)");
    REQUIRE(lexed.diagnostics.empty());
    const auto parsed = ryo::compiler::parse(lexed.tokens);
    CHECK(parsed.diagnostics.empty());
    CHECK(parsed.source.has_value());
}

TEST_CASE("parser requires a type for an uninitialized local")
{
    const auto lexed = ryo::compiler::Lexer { }.lex(R"(
func main() {
    var value;
}
)");
    REQUIRE(lexed.diagnostics.empty());
    const auto parsed = ryo::compiler::parse(lexed.tokens);
    CHECK_FALSE(parsed.diagnostics.empty());
    CHECK_FALSE(parsed.source.has_value());
}
