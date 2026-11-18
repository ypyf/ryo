#include <ryo/compiler/driver.hpp>

#include <doctest/doctest.h>

#include <algorithm>

#include <chrono>
#include <filesystem>
#include <fstream>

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

TEST_CASE("Copy marker permits copying and rejects explicit Drop")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << "package main\n"
        << "type Point struct { x int }\n"
        << "func (Point) Copy() {}\n"
        << "func main() { p := Point{x: 1}; q := p; drop(q) }\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    REQUIRE_FALSE(result.diagnostics.empty());
    CHECK(result.diagnostics.back().message == "cannot drop a Copy value");
}

TEST_CASE("user-defined structures are Move-only without a Copy marker")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << "package main\n"
        << "type Item struct { id int }\n"
        << "func main() { item := new(Item{id: 1}); other := item; drop(item); drop(other) }\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    REQUIRE_FALSE(result.diagnostics.empty());
    CHECK(result.diagnostics.front().message.find("moved value") != std::string::npos);
}

TEST_CASE("Copy generic enum constraints reject Move-only arguments")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << "package main\n"
        << "type Maybe[T: Copy] enum { None; Some(T) }\n"
        << "type Item struct { id int }\n"
        << "func consume(value Maybe[Item]) {}\n"
        << "func main() {}\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    REQUIRE_FALSE(result.diagnostics.empty());
    CHECK(result.diagnostics.front().message.find("does not satisfy its interface constraint")
        != std::string::npos);
}

TEST_CASE("Move-only enum values reject use after move")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << "package main\n"
        << "type Choice enum { Number(int); Empty }\n"
        << "func main() { first := Choice.Number(1); second := first; value := first }\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "use of moved value `first`");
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
        << "type Choice enum { Value(int); Empty }\n"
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
        << "type Item struct { value int }\n"
        << "func (Item) Read() string { return \"x\" }\n"
        << "func use[T: Readable](value T) {}\n"
        << "func main() { item := Item{value: 1}; use[Item](item) }\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    CHECK(result.diagnostics.empty());
}

TEST_CASE("string satisfies the intrinsic Copy constraint")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << "package main\n"
        << "type Maybe[T: Copy] enum { None; Some(T) }\n"
        << "func consume(value Maybe[string]) {}\n"
        << "func main() {}\n";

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
        << "type int struct { value bool }\n"
        << "type Copy struct { value bool }\n"
        << "func print(value int) {}\n"
        << "func panic(value int) {}\n"
        << "func main() { value := int{value: true}; marker := Copy{value: false}; print(value); panic(int{value: false}) }\n";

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
        << "type int struct { value bool }\n"
        << "func consume(value int) {}\n"
        << "func main() { consume(1) }\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    REQUIRE_FALSE(result.diagnostics.empty());
    CHECK(result.diagnostics.front().message.find("argument type does not match")
        != std::string::npos);
}

TEST_CASE("user-defined Copy requires the exact marker signature")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << "package main\n"
        << "type Item struct { value int }\n"
        << "func (Item) Copy(value int) {}\n"
        << "func main() {}\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    REQUIRE_FALSE(result.diagnostics.empty());
    CHECK(result.diagnostics.front().message.find("Copy` marker must have signature")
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
