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
            / ("ryo-semantic-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(path_);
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
    if (!lexed.diagnostics.empty()) return std::nullopt;
    auto parsed = ryo::compiler::parse(lexed.tokens);
    if (!parsed.source.has_value()) return std::nullopt;
    std::vector<ryo::compiler::SourceFile> files;
    files.push_back(std::move(*parsed.source));
    return ryo::compiler::SemanticAnalyzer { files }.analyze().diagnostics;
}

TEST_CASE("unknown type diagnostics point to the type name")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << "package main\n"
        << "type User struct {\n"
        << "\tid int\n"
        << "\tname string\n"
        << "}\n"
        << "func main() {}\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    REQUIRE_FALSE(result.diagnostics.empty());
    const auto &diagnostic = result.diagnostics.front();
    CHECK(diagnostic.message == "unknown type `int`");
    CHECK(diagnostic.line == 3);
    CHECK(diagnostic.column == 5);
}

TEST_CASE("an omitted uses clause has an empty algebraic effect bound")
{
    const auto diagnostics = effect_diagnostics(R"(
package main
type Ask effect { value() i64 }
func read() i64 { return Ask.value() }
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
package main
type Ask effect { value() i64 }
type Answer struct { number i64 }
handler (h Answer) { value() { return resume(h.number) } }
func read() i64 uses [Ask] { return Ask.value() }
func main() {
    result := handle read() with { Answer{number: 41} }
    print(result)
}
)");
    REQUIRE(diagnostics.has_value());
    CHECK(diagnostics->empty());
}

TEST_CASE("effect contracts and lexical handler selection reach MIR")
{
    const auto lexed = ryo::compiler::Lexer { }.lex(R"(
package main
type Ask effect { value() i64 }
type Answer struct { number i64 }
handler (h Answer) { value() { return resume(h.number) } }
func read() i64 uses [Ask] { return Ask.value() }
func main() { handle read() with { Answer{number: 41} } }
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

    const auto read = std::ranges::find_if(mir.functions,
        [](const auto &function) { return function.name == "read"; });
    REQUIRE(read != mir.functions.end());
    REQUIRE(read->effect_bounds.size() == 1);
    CHECK(mir.types[read->effect_bounds.front()].expression.name == "Ask");

    const auto main = std::ranges::find_if(mir.functions,
        [](const auto &function) { return function.name == "main"; });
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
    const auto handler = std::ranges::find_if(mir.functions, [&](const auto &function) {
        return function.id == binding.operations.front().function;
    });
    REQUIRE(handler != mir.functions.end());
    CHECK(handler->name == "value");

    CHECK(read->continuation_points.size() == 1);
    CHECK(read->continuation_points.front().effects.size() == 1);
    CHECK(mir.types[read->continuation_points.front().effects.front()].expression.name == "Ask");
}

TEST_CASE("resume uses the operation result type and is one shot")
{
    const auto diagnostics = effect_diagnostics(R"(
package main
type Ask effect { value() i64 }
type Answer struct { number i64 }
handler (h Answer) {
    value() {
    first := resume("wrong")
    return resume(h.number)
    }
}
func read() i64 uses [Ask] { return Ask.value() }
func main() { print(handle read() with { Answer{number: 41} }) }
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
package main
type Ask effect { value() i64 }
type Answer struct { number i64 }
handler (h Answer) {
    value() {
    if h.number > 0 { return resume(h.number) } else { return resume(0) }
    }
}
func read() i64 uses [Ask] { return Ask.value() }
func main() { print(handle read() with { Answer{number: 1} }) }
)");
    REQUIRE(branches.has_value());
    CHECK(branches->empty());

    const auto loop = effect_diagnostics(R"(
package main
type Ask effect { value() i64 }
type Answer struct { number i64 }
handler (h Answer) {
    value() {
    while h.number > 0 { resume(h.number) }
    return 0
    }
}
func read() i64 uses [Ask] { return Ask.value() }
func main() { print(handle read() with { Answer{number: 1} }) }
)");
    REQUIRE(loop.has_value());
    CHECK(std::ranges::any_of(*loop, [](const auto &diagnostic) {
        return diagnostic.message == "handler may resume a continuation more than once";
    }));
}

TEST_CASE("a normally completing handler must resume its continuation")
{
    const auto missing = effect_diagnostics(R"(
package main
type Ask effect { value() i64 }
type Answer struct {}
handler (Answer) { value() { return 41 } }
func read() i64 uses [Ask] { return Ask.value() }
func main() { print(handle read() with { Answer{} }) }
)");
    REQUIRE(missing.has_value());
    CHECK(std::ranges::any_of(*missing, [](const auto &diagnostic) {
        return diagnostic.message == "handler may complete without resuming its continuation";
    }));

    const auto terminating = effect_diagnostics(R"(
package main
type Ask effect { value() i64 }
type Answer struct {}
handler (Answer) { value() { panic() } }
func read() i64 uses [Ask] { return Ask.value() }
func main() { print(handle read() with { Answer{} }) }
)");
    REQUIRE(terminating.has_value());
    CHECK(terminating->empty());
}

TEST_CASE("generic payloadless variants need an expected type or type arguments")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << "package main\n"
        << "type Maybe[T] enum { None; Some(T) }\n"
        << "func main() { value := Maybe.None }\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    REQUIRE_FALSE(result.diagnostics.empty());
    CHECK(result.diagnostics.front().message == "cannot infer enum type arguments");
}

TEST_CASE("an enum variant is a value rather than an assignment location")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << "package main\n"
        << "type Choice enum { Empty }\n"
        << "func main() { Choice.Empty = Choice.Empty }\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    REQUIRE_FALSE(result.diagnostics.empty());
    CHECK(result.diagnostics.front().message == "assignment target is not a location");
}

TEST_CASE("an invalid switch pattern reports an error without crashing")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << "package main\n"
        << "type Choice enum { Empty }\n"
        << "func main() { switch Choice.Empty { case Choice.Empty(value): return } }\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    REQUIRE_FALSE(result.diagnostics.empty());
    CHECK(result.diagnostics.front().message == "switch case has no payload to bind or discard");
}

TEST_CASE("a payload variant cannot be matched without binding or discard")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << "package main\n"
        << "type Choice enum { Value(i64); Empty }\n"
        << "func main() { switch Choice.Value(1) { case Choice.Value: return; case Choice.Empty: return } }\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    REQUIRE_FALSE(result.diagnostics.empty());
    CHECK(result.diagnostics.front().message == "switch case must bind or discard its payload");
}

TEST_CASE("interfaces are satisfied by the implicit method set")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << "package main\n"
        << "type Readable interface { Read() string }\n"
        << "type Item struct { value i64 }\n"
        << "func (Item) Read() string { return \"x\" }\n"
        << "func use[T: Readable](value T) {}\n"
        << "func main() { item := Item{value: 1}; use[Item](item) }\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    CHECK(result.diagnostics.empty());
}

TEST_CASE("source declarations shadow core type and operation names")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << "package main\n"
        << "type i64 struct { value bool }\n"
        << "type Marker struct { value bool }\n"
        << "func print(value i64) {}\n"
        << "func panic(value i64) {}\n"
        << "func main() { value := i64{value: true}; marker := Marker{value: false}; print(value); panic(i64{value: false}) }\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    CHECK(result.diagnostics.empty());
}

TEST_CASE("a shadowed type remains distinct from the literal type")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << "package main\n"
        << "type i64 struct { value bool }\n"
        << "func consume(value i64) {}\n"
        << "func main() { consume(1) }\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    REQUIRE_FALSE(result.diagnostics.empty());
    CHECK(result.diagnostics.front().message.find("argument type does not match")
        != std::string::npos);
}

TEST_CASE("interface constraints reject a pure recursive cycle")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << "package main\n"
        << "type A[T: B[T]] interface {}\n"
        << "type B[T: A[T]] interface {}\n"
        << "func main() {}\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    REQUIRE_FALSE(result.diagnostics.empty());
    CHECK(result.diagnostics.front().message.find("interface constraint cycle")
        != std::string::npos);
}

TEST_CASE("interface constraints retain a recursive cycle with method requirements")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << "package main\n"
        << "type A[T: B[T]] interface { foo() }\n"
        << "type B[T: A[T]] interface { bar() }\n"
        << "func main() {}\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    CHECK(std::none_of(result.diagnostics.begin(), result.diagnostics.end(),
        [](const auto &diagnostic) {
            return diagnostic.message.find("interface constraint cycle") != std::string::npos;
        }));
}
