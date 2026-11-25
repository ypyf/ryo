#include <ryo/compiler/driver.hpp>
#include <ryo/compiler/lexer.hpp>
#include <ryo/compiler/parser.hpp>
#include <ryo/compiler/semantic.hpp>

#include <doctest/doctest.h>

#include <algorithm>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>

namespace {

class TemporaryPackage {
public:
    TemporaryPackage()
    {
        path_ = std::filesystem::temp_directory_path()
            / ("ryo-semantic-test-"
                + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(path_);
        std::ofstream(path_ / "ryo.toml") << "name = \"semantic-test\"\n";
    }

    ~TemporaryPackage()
    {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    [[nodiscard]] const std::filesystem::path &path() const { return path_; }

private:
    std::filesystem::path path_;
};

}

std::optional<std::vector<ryo::compiler::SemanticDiagnostic>> effect_diagnostics(
    std::string_view source)
{
    const auto lexed = ryo::compiler::Lexer { }.lex(source);
    if (!lexed.diagnostics.empty())
        return std::nullopt;
    auto parsed = ryo::compiler::parse(lexed.tokens);
    if (!parsed.source.has_value())
        return std::nullopt;
    std::vector<ryo::compiler::SourceFile> files;
    files.push_back(std::move(*parsed.source));
    return ryo::compiler::SemanticAnalyzer { files }.analyze().diagnostics;
}

TEST_CASE("unknown type diagnostics point to the type name")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << "type User struct {\n"
                                               << "\tid int,\n"
                                               << "\tname string,\n"
                                               << "}\n"
                                               << "func main() {}\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
    });

    REQUIRE_FALSE(result.diagnostics.empty());
    const auto &diagnostic = result.diagnostics.front();
    CHECK(diagnostic.message == "unknown type `int`");
    CHECK(diagnostic.line == 2);
    CHECK(diagnostic.column == 5);
}

TEST_CASE("explicit generic function arguments must name valid types")
{
    const auto diagnostics = effect_diagnostics(R"(
func identity[T](value T) T { return value ;}
func main() { value := identity[Missing](1) ;}
)");
    REQUIRE(diagnostics.has_value());
    CHECK(std::ranges::any_of(*diagnostics,
        [](const auto &diagnostic) { return diagnostic.message == "unknown type `Missing`"; }));
}

TEST_CASE("nil receives its pointer type from an expected type")
{
    const auto diagnostics = effect_diagnostics(R"(
type Item struct {}
func accept(value *Item) *Item { return value ;}
func main() {
    var first *Item = nil;
    second := accept(nil);
    items := []Item(nil, usize(0));
    print(first == nil);
    print(nil != second);
    print(items.len);
}
)");
    REQUIRE(diagnostics.has_value());
    CHECK(diagnostics->empty());
}

TEST_CASE("nil without a pointer type context is rejected")
{
    const auto diagnostics = effect_diagnostics(R"(
func main() { value := nil ;}
)");
    REQUIRE(diagnostics.has_value());
    CHECK(std::ranges::any_of(*diagnostics, [](const auto &diagnostic) {
        return diagnostic.message == "`nil` requires an expected pointer type";
    }));
}

TEST_CASE("an omitted uses clause has an empty algebraic effect bound")
{
    const auto diagnostics = effect_diagnostics(R"(
type Ask effect { value() i64; }
func read() i64 { return Ask.value() ;}
func main() {}
)");
    REQUIRE(diagnostics.has_value());
    CHECK(std::ranges::any_of(*diagnostics, [](const auto &diagnostic) {
        return diagnostic.message == "effect `Ask` exceeds uses bound";
    }));
}

TEST_CASE("a lexical handler discharges the effect of a call")
{
    const auto diagnostics = effect_diagnostics(R"(
type Ask effect { value() i64; }
type Answer struct { number i64 }
handler (h Answer) { value() { return resume(h.number) ;} }
func read() i64 uses [Ask] { return Ask.value() ;}
func main() {
    result := read() with { Answer{number: 41} };
    print(result);
}
)");
    REQUIRE(diagnostics.has_value());
    CHECK(diagnostics->empty());
}

TEST_CASE("effect contracts and lexical handler selection reach MIR")
{
    const auto lexed = ryo::compiler::Lexer { }.lex(R"(
type Ask effect { value() i64; }
type Answer struct { number i64 }
handler (h Answer) { value() { return resume(h.number) ;} }
func read() i64 uses [Ask] { return Ask.value() ;}
func main() { read() with { Answer{number: 41} }; }
)");
    REQUIRE(lexed.diagnostics.empty());
    auto parsed = ryo::compiler::parse(lexed.tokens);
    REQUIRE(parsed.source.has_value());
    std::vector<ryo::compiler::SourceFile> files;
    files.push_back(std::move(*parsed.source));
    const auto analyzed = ryo::compiler::SemanticAnalyzer { files }.analyze();
    REQUIRE(analyzed.diagnostics.empty());
    const auto verified = ryo::compiler::verify_hir(analyzed.hir_program);
    REQUIRE(verified.valid());
    auto mir = ryo::compiler::MirBuilder { }.lower(*verified.verified);
    ryo::compiler::analyze_mir_continuations(mir);
    const auto mir_verification = ryo::compiler::MirVerifier { }.verify(mir);
    std::string verification_messages;
    for (const auto &diagnostic : mir_verification.diagnostics)
        verification_messages += diagnostic.message + "\n";
    INFO(verification_messages);
    REQUIRE(mir_verification.valid());

    const auto read = std::ranges::find_if(
        mir.functions, [](const auto &function) { return function.name == "read"; });
    REQUIRE(read != mir.functions.end());
    REQUIRE(read->effect_bounds.size() == 1);
    CHECK(mir.types[read->effect_bounds.front()].expression.name == "Ask");

    const auto main = std::ranges::find_if(
        mir.functions, [](const auto &function) { return function.name == "main"; });
    REQUIRE(main != mir.functions.end());
    const ryo::compiler::MirInstruction *begin = nullptr;
    for (const auto &block : main->blocks)
        for (const auto &instruction : block.instructions)
            if (instruction.opcode == ryo::compiler::MirOpcode::HandleBegin)
                begin = &instruction;
    REQUIRE(begin != nullptr);
    REQUIRE(begin->handler_bindings.size() == 1);
    const auto &binding = begin->handler_bindings.front();
    CHECK(mir.types[binding.effect_type].expression.name == "Ask");
    CHECK(binding.entry == 0);
    REQUIRE(binding.operations.size() == 1);
    CHECK(binding.operations.front().name == "value");
    const auto handler = std::ranges::find_if(mir.functions,
        [&](const auto &function) { return function.id == binding.operations.front().function; });
    REQUIRE(handler != mir.functions.end());
    CHECK(handler->name == "value");

    CHECK(read->continuation_points.size() == 1);
    CHECK(read->continuation_points.front().effects.size() == 1);
    CHECK(mir.types[read->continuation_points.front().effects.front()].expression.name == "Ask");
}

TEST_CASE("resume uses the operation result type and is one shot")
{
    const auto diagnostics = effect_diagnostics(R"(
type Ask effect { value() i64; }
type Answer struct { number i64 }
handler (h Answer) {
    value() {
    first := resume("wrong");
    return resume(h.number);
    }
}
func read() i64 uses [Ask] { return Ask.value() ;}
func main() { print(read() with { Answer{number: 41} }); }
)");
    REQUIRE(diagnostics.has_value());
    CHECK(std::ranges::any_of(*diagnostics, [](const auto &diagnostic) {
        return diagnostic.message == "resume argument type does not match operation result";
    }));
    CHECK(std::ranges::any_of(*diagnostics, [](const auto &diagnostic) {
        return diagnostic.message == "handler may resume a continuation more than once";
    }));
}

TEST_CASE("one-shot analysis joins branches and detects repeated loop resumes")
{
    const auto branches = effect_diagnostics(R"(
type Ask effect { value() i64; }
type Answer struct { number i64 }
handler (h Answer) {
    value() {
    if h.number > 0 { return resume(h.number) ;} else { return resume(0); }
    }
}
func read() i64 uses [Ask] { return Ask.value() ;}
func main() { print(read() with { Answer{number: 1} }); }
)");
    REQUIRE(branches.has_value());
    CHECK(branches->empty());

    const auto loop = effect_diagnostics(R"(
type Ask effect { value() i64; }
type Answer struct { number i64 }
handler (h Answer) {
    value() {
    while h.number > 0 { resume(h.number); }
    return 0;
    }
}
func read() i64 uses [Ask] { return Ask.value() ;}
func main() { print(read() with { Answer{number: 1} }); }
)");
    REQUIRE(loop.has_value());
    CHECK(std::ranges::any_of(*loop, [](const auto &diagnostic) {
        return diagnostic.message == "handler may resume a continuation more than once";
    }));
}

TEST_CASE("a normally completing handler must resume its continuation")
{
    const auto missing = effect_diagnostics(R"(
type Ask effect { value() i64; }
type Answer struct {}
handler (Answer) { value() { return 41 ;} }
func read() i64 uses [Ask] { return Ask.value() ;}
func main() { print(read() with { Answer{} }); }
)");
    REQUIRE(missing.has_value());
    CHECK(std::ranges::any_of(*missing, [](const auto &diagnostic) {
        return diagnostic.message == "handler may complete without resuming its continuation";
    }));

    const auto terminating = effect_diagnostics(R"(
type Ask effect { value() i64; }
type Answer struct {}
handler (Answer) { value() { panic(); } }
func read() i64 uses [Ask] { return Ask.value() ;}
func main() { print(read() with { Answer{} }); }
)");
    REQUIRE(terminating.has_value());
    CHECK(terminating->empty());
}

TEST_CASE("generic payloadless variants need an expected type or type arguments")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << "type Maybe[T] enum { None, Some(T) }\n"
                                               << "func main() { value := Maybe.None; }\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
    });

    REQUIRE_FALSE(result.diagnostics.empty());
    CHECK(result.diagnostics.front().message == "cannot infer enum type arguments");
}

TEST_CASE("an enum variant is a value rather than an assignment location")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << "type Choice enum { Empty }\n"
                                               << "func main() { Choice.Empty = Choice.Empty; }\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
    });

    REQUIRE_FALSE(result.diagnostics.empty());
    CHECK(result.diagnostics.front().message == "assignment target is not a location");
}

TEST_CASE("an invalid switch pattern reports an error without crashing")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << "type Choice enum { Empty }\n"
        << "func main() { switch Choice.Empty { case Choice.Empty(value): return; } }\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
    });

    REQUIRE_FALSE(result.diagnostics.empty());
    CHECK(result.diagnostics.front().message == "switch case has no payload to bind or discard");
}

TEST_CASE("a payload variant cannot be matched without binding or discard")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << "type Choice enum { Value(i64), Empty }\n"
        << "func main() { switch Choice.Value(1) { case Choice.Value: return; case Choice.Empty: "
           "return; } }\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
    });

    REQUIRE_FALSE(result.diagnostics.empty());
    CHECK(result.diagnostics.front().message == "switch case must bind or discard its payload");
}

TEST_CASE("interfaces compare all explicit method parameters")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << "type Readable interface { Read(value Item) string; }\n"
        << "type Item struct { value i64 }\n"
        << "func Item.Read(value Item) string { return \"x\"; }\n"
        << "func use[T: Readable](value T) {}\n"
        << "func main() { item := Item{value: 1}; use[Item](item); }\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
    });

    CHECK(result.diagnostics.empty());
}

TEST_CASE("value method calls only take the address of addressable values")
{
    const auto diagnostics = effect_diagnostics(R"(
type Box struct {}
func Box.pointer(self *Box) {}
func Box.value(self Box) {}
func make() Box { return Box{}; }
func main() {
    make().pointer();
    box := Box{};
    pointer := &box;
    pointer.value();
}
)");
    REQUIRE(diagnostics.has_value());
    REQUIRE(diagnostics->size() == 2);
    CHECK((*diagnostics)[0].message == "argument 1 type mismatch: expected `*Box`, got `Box`");
    CHECK((*diagnostics)[1].message == "argument 1 type mismatch: expected `Box`, got `*Box`");
}

TEST_CASE("structure literal method calls require explicit address-of")
{
    const auto diagnostics = effect_diagnostics(R"(
type Box struct {}
func Box.pointer(self *Box) {}
func main() { Box{}.pointer(); }
)");
    REQUIRE(diagnostics.has_value());
    CHECK(std::ranges::any_of(*diagnostics, [](const auto &diagnostic) {
        return diagnostic.message == "argument 1 type mismatch: expected `*Box`, got `Box`";
    }));
}

TEST_CASE("function and method calls report the same argument mismatches")
{
    const auto diagnostics = effect_diagnostics(R"(
type Box struct {}
func use(value *Box, count i64) {}
func Box.use(value *Box, count i64) {}
func main() {
    use(Box{}, true);
    Box.use(Box{}, true);
    Box{}.use(true);
    box := Box{};
    box.use(1);
}
)");
    REQUIRE(diagnostics.has_value());
    REQUIRE(diagnostics->size() == 6);
    for (std::size_t index = 0; index < diagnostics->size(); index += 2) {
        CHECK((*diagnostics)[index].message
            == "argument 1 type mismatch: expected `*Box`, got `Box`");
        CHECK((*diagnostics)[index + 1].message
            == "argument 2 type mismatch: expected `i64`, got `bool`");
        CHECK(
            (*diagnostics)[index].span.begin_offset < (*diagnostics)[index + 1].span.begin_offset);
    }
}

TEST_CASE("slice types support nested elements, fields, indexing, and assignment")
{
    const auto diagnostics = effect_diagnostics(R"(
type Box struct { values [][]i32 }
func first[T](values []T) T { return values[0] ;}
func inspect(box Box, values []i32, index usize) i32 {
    values[index] = box.values[0][index];
    return values[index];
}
func main() {}
)");
    REQUIRE(diagnostics.has_value());
    CHECK(diagnostics->empty());
}

TEST_CASE("slice indexing requires an integer index")
{
    const auto diagnostics = effect_diagnostics(R"(
func read(values []i32, index bool) i32 { return values[index] ;}
func main() {}
)");
    REQUIRE(diagnostics.has_value());
    CHECK(std::ranges::any_of(*diagnostics, [](const auto &diagnostic) {
        return diagnostic.message == "slice index must be an integer";
    }));
}

TEST_CASE("slice-only fields are checked by semantic analysis")
{
    const auto length = effect_diagnostics(R"(
func length(values []i32) usize { return values.len ;}
func pointer(values []i32) *i32 { return values.ptr ;}
func main() {}
)");
    REQUIRE(length.has_value());
    CHECK(length->empty());

    const auto invalid = effect_diagnostics(R"(
func invalid(values []i32) i32 { return values.capacity ;}
func main() {}
)");
    REQUIRE(invalid.has_value());
    CHECK(std::ranges::any_of(*invalid, [](const auto &diagnostic) {
        return diagnostic.message == "unknown slice field `capacity`";
    }));
}

TEST_CASE("indexing a non-slice is rejected")
{
    const auto diagnostics = effect_diagnostics(R"(
func invalid(value i32) i32 { return value[0] ;}
func main() {}
)");
    REQUIRE(diagnostics.has_value());
    CHECK(std::ranges::any_of(*diagnostics,
        [](const auto &diagnostic) { return diagnostic.message == "indexing requires a slice"; }));
}

TEST_CASE("slice fields and nested indexing preserve their exact types")
{
    const auto diagnostics = effect_diagnostics(R"(
func view(values [][]i32, index usize) *[]i32 {
    row := values[index];
    return &row;
}
func read(values [][][]i32, i usize, j usize, k usize) i32 {
    return values[i][j][k];
}
func lengths(values []i32) usize {
    pointer := values.ptr;
    return values.len;
}
func main() {}
)");
    REQUIRE(diagnostics.has_value());
    CHECK(diagnostics->empty());
}

TEST_CASE("generic pointer parameters preserve slice pointees")
{
    const auto diagnostics = effect_diagnostics(R"(
func identity[T](value *T) *T { return value ;}
func main() {}
)");
    REQUIRE(diagnostics.has_value());
    CHECK(diagnostics->empty());
}

TEST_CASE("slice construction requires an element pointer and usize length")
{
    const auto valid = effect_diagnostics(R"(
func read(value *i32, count usize) i32 {
    items := []i32(value, count);
    return items[0];
}
func main() {}
)");
    REQUIRE(valid.has_value());
    CHECK(valid->empty());

    const auto invalid = effect_diagnostics(R"(
func invalid(value i32) []i32 {
    return []i32(value, 1);
}
func main() {}
)");
    REQUIRE(invalid.has_value());
    CHECK(std::ranges::any_of(*invalid, [](const auto &diagnostic) {
        return diagnostic.message == "slice conversion requires a pointer to its element type"
            || diagnostic.message == "slice conversion length must have type `usize`";
    }));
}

TEST_CASE("pointer equality is accepted but pointer offsets and slice equality are rejected")
{
    const auto pointer_equality = effect_diagnostics(R"(
func equal(left *i32, right *i32) bool { return left == right ;}
func main() {}
)");
    REQUIRE(pointer_equality.has_value());
    CHECK(pointer_equality->empty());

    const auto pointer_offset = effect_diagnostics(R"(
func offset(pointer *i32) *i32 { return pointer + 1 ;}
func main() {}
)");
    REQUIRE(pointer_offset.has_value());
    CHECK(std::ranges::any_of(*pointer_offset, [](const auto &diagnostic) {
        return diagnostic.message == "arithmetic operands must have the same integer type";
    }));

    const auto slice_equality = effect_diagnostics(R"(
func equal(left []i32, right []i32) bool { return left == right ;}
func main() {}
)");
    REQUIRE(slice_equality.has_value());
    CHECK(std::ranges::any_of(*slice_equality, [](const auto &diagnostic) {
        return diagnostic.message == "slice equality is not supported";
    }));
}

TEST_CASE("source declarations shadow core type and operation names")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << "type i64 struct { value bool }\n"
        << "type Marker struct { value bool }\n"
        << "func print(value i64) {}\n"
        << "func panic(value i64) {}\n"
        << "func main() { value := i64{value: true}; marker := Marker{value: false}; print(value); "
           "panic(i64{value: false}); }\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
    });

    CHECK(result.diagnostics.empty());
}

TEST_CASE("a shadowed type remains distinct from the literal type")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << "type i64 struct { value bool }\n"
                                               << "func consume(value i64) {}\n"
                                               << "func main() { consume(1); }\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
    });

    REQUIRE_FALSE(result.diagnostics.empty());
    CHECK(result.diagnostics.front().message
        == "argument 1 type mismatch: expected `i64`, got `isize`");
}

TEST_CASE("interface constraints reject a pure recursive cycle")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << "type A[T: B[T]] interface {}\n"
                                               << "type B[T: A[T]] interface {}\n"
                                               << "func main() {}\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
    });

    REQUIRE_FALSE(result.diagnostics.empty());
    CHECK(
        result.diagnostics.front().message.find("interface constraint cycle") != std::string::npos);
}

TEST_CASE("interface constraints retain a recursive cycle with method requirements")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << "type A[T: B[T]] interface { foo() }\n"
                                               << "type B[T: A[T]] interface { bar() }\n"
                                               << "func main() {}\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
    });

    CHECK(std::none_of(
        result.diagnostics.begin(), result.diagnostics.end(), [](const auto &diagnostic) {
            return diagnostic.message.find("interface constraint cycle") != std::string::npos;
        }));
}
