#include <ryo/compiler/lexer.hpp>
#include <ryo/compiler/parser.hpp>

#include <doctest/doctest.h>

TEST_CASE("parser accepts a line break before a function body")
{
    const auto lexed = ryo::compiler::Lexer { }.lex(
        "func main()\n{}\n");
    REQUIRE(lexed.diagnostics.empty());
    const auto parsed = ryo::compiler::parse(lexed.tokens);

    CHECK(parsed.diagnostics.empty());
}
TEST_CASE("parser does not require a terminator after a block statement")
{
    const auto lexed = ryo::compiler::Lexer { }.lex(
        "func main() { if true {} value := 1; }\n");
    REQUIRE(lexed.diagnostics.empty());
    const auto parsed = ryo::compiler::parse(lexed.tokens);

    CHECK(parsed.diagnostics.empty());
}

TEST_CASE("parser accepts a line break after the struct keyword")
{
    const auto lexed = ryo::compiler::Lexer { }.lex(
        "type Item struct\n{ id int }\nfunc main() {}\n");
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
    result := handle compute() with {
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

TEST_CASE("parser accepts explicit slice construction")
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
    CHECK(parsed.source.has_value());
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
