#include <ryo/compiler/driver.hpp>
#include <ryo/compiler/lexer.hpp>
#include <ryo/compiler/parser.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace {

class TemporaryPackage {
public:
    TemporaryPackage()
    {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() / ("ryo-driver-test-" + std::to_string(stamp));
        std::filesystem::create_directories(path_);
    }

    ~TemporaryPackage()
    {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    [[nodiscard]] const std::filesystem::path &path() const
    {
        return path_;
    }

private:
    std::filesystem::path path_;
};

} // namespace

TEST_CASE("print emits structural output without moving its operand")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Inner struct { value int }
type Outer struct { child Inner; label string }
type Choice enum { Empty; Item(Inner) }
func show[T](value T) { print(value) }
func relay[T](value T) { show[T](value) }
func showRef[T](value &T) { print(value) }
func main() {
    outer := Outer{child: Inner{value: 7}, label: "a\nb"}
    print(true)
    print(-42)
    print("plain")
    print(outer)
    print(outer)
    print(Choice.Item(Inner{value: 9}))
    print(Choice.Empty)
    result := print(1)
    print(result)
    show(123)
    show(true)
    relay[string]("nested")
    show(Choice.Item(Inner{value: 8}))
    showRef[Outer](outer)
}
)ryo";

    const auto executable = package.path() / "print-program";
    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .output = executable,
    });
    REQUIRE(result.success);

    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \""
        + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(std::istreambuf_iterator<char> { stream },
        std::istreambuf_iterator<char> { });
    CHECK(actual == "true\n-42\nplain\n"
                    "Outer{child: Inner{value: 7}, label: \"a\\nb\"}\n"
                    "Outer{child: Inner{value: 7}, label: \"a\\nb\"}\n"
                    "Choice.Item(Inner{value: 9})\nChoice.Empty\n1\n()\n"
                    "123\ntrue\nnested\nChoice.Item(Inner{value: 8})\n"
                    "Outer{child: Inner{value: 7}, label: \"a\\nb\"}\n");
}

TEST_CASE("print preserves empty and long formatted strings")
{
    TemporaryPackage package;
    const std::string long_text(10000, 'x');
    std::ofstream(package.path() / "main.ryo")
        << "package main\n"
           "type Box struct { value string }\n"
           "func main() {\n"
           "    print(\"\")\n"
           "    value := \""
        << long_text
        << "\"\n"
           "    print(value)\n"
           "    print(Box{value: value})\n"
           "}\n";

    const auto executable = package.path() / "print-long-string";
    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .output = executable,
    });
    REQUIRE(result.success);

    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \""
        + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(std::istreambuf_iterator<char> { stream },
        std::istreambuf_iterator<char> { });
    CHECK(actual == "\n" + long_text + "\nBox{value: \"" + long_text + "\"}\n");
}

TEST_CASE("print rejects a moved Owned value")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Item struct { value int }
func main() {
    first := Item{value: 1}
    second := first
    print(first)
}
)ryo";
    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });
    CHECK_FALSE(result.success);
    REQUIRE_FALSE(result.diagnostics.empty());
    CHECK(result.diagnostics.front().message == "use of moved value `first`");
}

TEST_CASE("generic Copy constraints preserve value semantics through MIR analysis")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Point struct { x int }
func (Point) Copy() {}
func identity[T: Copy](value T) T { return value }
func main() {
    point := Point{x: 7}
    copied := identity[Point](point)
    print(point)
    print(copied)
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .output = package.path() / "copy-program",
    });
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \""
        + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(std::istreambuf_iterator<char> { stream },
        std::istreambuf_iterator<char> { });
    CHECK(actual == "Point{x: 7}\nPoint{x: 7}\n");
}

TEST_CASE("monomorphization emits only functions reachable from main")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
func main() {}
func unreachable(value int) int { return value }
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .emit = ryo::compiler::EmitKind::LlvmIr,
        .opt_level = ryo::compiler::OptLevel::O0,
    });

    REQUIRE(result.success);
    CHECK(result.debug_output.find("unreachable") == std::string::npos);
}

TEST_CASE("qualified enum variants use inferred arguments and type aliases")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Maybe[T] enum { None; Some(T) }
type IntMaybe = Maybe[int]
type GenericMaybe[T] = Maybe[T]
func some(value int) Maybe[int] { return Maybe.Some(value) }
func empty() Maybe[int] { return Maybe.None }
func main() {
    print(some(7))
    inferred := Maybe.Some(11)
    print(inferred)
    second := IntMaybe.Some(9)
    print(second)
    print(Maybe[int].None)
    print(IntMaybe.None)
    print(GenericMaybe[int].None)
    print(empty())
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .output = package.path() / "enum-program",
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \""
        + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(std::istreambuf_iterator<char> { stream },
        std::istreambuf_iterator<char> { });
    CHECK(actual == "Maybe.Some(7)\nMaybe.Some(11)\nMaybe.Some(9)\n"
                    "Maybe.None\nMaybe.None\nMaybe.None\nMaybe.None\n");
}

TEST_CASE("a local name takes precedence over an enum type in a selector")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Choice enum { Value }
type Box struct { Value int }
func main() {
    Choice := Box{Value: 4}
    print(Choice.Value)
}
)ryo";
    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .output = package.path() / "selector-program",
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \""
        + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(std::istreambuf_iterator<char> { stream },
        std::istreambuf_iterator<char> { });
    CHECK(actual == "4\n");
}

TEST_CASE("switch payload binding does not affect state after the switch")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Option[T] enum { Some(T); None }
type User struct { id int; name string }
func getUser(id int) Option[User] {
    if id > 0 {
        return Option.Some(User{id: id, name: "Alice"})
    } else {
        return Option.None
    }
}
func show(choice Option[User]) {
    switch choice {
    case Option.Some(user):
        print(user.name)
    case Option.None:
        print("missing")
    }
}
func main() {
    show(getUser(1))
    show(getUser(0))
}
)ryo";
    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .output = package.path() / "switch-program",
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \""
        + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(std::istreambuf_iterator<char> { stream },
        std::istreambuf_iterator<char> { });
    CHECK(actual == "Alice\nmissing\n");
}

TEST_CASE("if case matches one enum variant and binds its payload")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type User struct { id int; name string }
type Option[T] enum { Some(T); None }

func getUser(id int) Option[User] {
    if id > 0 {
        return Option.Some(User{id: id, name: "Mark Wang"})
    } else {
        return Option.None
    }
}

func printName(user User) { print(user.name) }

func main() {
    user := getUser(42)
    if user case Option.Some(value) {
        printName(value)
    } else {
        print("missing")
    }
    missing := getUser(0)
    if missing case Option.Some(value) {
        printName(value)
    } else {
        print("missing")
    }
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .output = package.path() / "if-case-program",
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \""
        + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(std::istreambuf_iterator<char> { stream },
        std::istreambuf_iterator<char> { });
    CHECK(actual == "Mark Wang\nmissing\n");
}

TEST_CASE("if case can continue matching the same enum after a failed payload match")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Item struct { id int }
type Option[T] enum { Some(T); None }

func show(user Option[Item]) {
    if user case Option.Some(value) {
        print(value.id)
    } else if user case Option.None {
        print("missing")
    }
}

func main() {
    show(Option[Item].Some(Item{id: 7}))
    show(Option[Item].None)
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .output = package.path() / "if-case-chain-program",
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \""
        + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(std::istreambuf_iterator<char> { stream },
        std::istreambuf_iterator<char> { });
    CHECK(actual == "7\nmissing\n");
}

TEST_CASE("if case copies Copy payloads without consuming an Owned enum")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Item struct { id int }
type Choice enum { Number(int); Object(Item) }

func inspect(choice Choice) {
    if choice case Choice.Number(number) {
        print(number)
    }
    switch choice {
    case Choice.Number(number):
        print(number)
    case Choice.Object(item):
        print(item.id)
    }
}

func main() {
    inspect(Choice.Number(3))
    inspect(Choice.Object(Item{id: 9}))
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .output = package.path() / "if-case-copy-program",
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \""
        + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(std::istreambuf_iterator<char> { stream },
        std::istreambuf_iterator<char> { });
    CHECK(actual == "3\n3\n9\n");
}

TEST_CASE("if case marks an enum unavailable after a path moves its payload")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Item struct { id int }
type Option[T] enum { Some(T); None }

func main() {
    user := Option.Some(Item{id: 7})
    if user case Option.Some(value) {
        print(value.id)
    }
    print(user)
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "use of moved value `user`");
}

TEST_CASE("switch accepts an explicit payload discard")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Item struct { id int }
type Option[T] enum { Some(T); None }

func main() {
    user := Option.Some(new(Item{id: 7}))
    switch user {
    case Option.Some(discard):
        print("discarded")
    case Option.None:
        print("missing")
    }
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .output = package.path() / "discard-program",
    });
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \""
        + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(std::istreambuf_iterator<char> { stream },
        std::istreambuf_iterator<char> { });
    CHECK(actual == "discarded\n");
}

TEST_CASE("switch tag matching leaves a payloadless scrutinee available")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Item struct { id int }
type Option[T] enum { Some(T); None }

func inspect(choice Option[Item]) {
    switch choice {
    case Option.Some(item):
        print(item.id)
    case Option.None:
        drop(choice)
    }
}

func main() {
    inspect(Option[Item].None)
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    CHECK(result.success);
}

TEST_CASE("driver rejects a missing package directory")
{
    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = "/tmp/ryo-package-that-does-not-exist",
        .output = "/tmp/ryo-output",
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "package directory does not exist");
}

TEST_CASE("driver rejects a package without source files")
{
    TemporaryPackage package;
    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .output = package.path() / "out",
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "package contains no non-hidden .ryo source files");
}

TEST_CASE("driver validates the package header before compilation")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << "func main() {}\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .output = package.path() / "out",
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().line == 1);
    CHECK(result.diagnostics.front().column == 1);
    CHECK(result.diagnostics.front().message == "source file must begin with `package main`");
}

TEST_CASE("driver reports declaration errors after parsing")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << "package main\n"
           "type Item struct { id int; id bool }\n"
           "func main() {}\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "duplicate structure field `id`");
}

TEST_CASE("HIR dump shows resolved semantic operations")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Item struct { id int }
func main() {
    item := new(Item{id: 1})
    drop(item)
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .emit_hir = true,
    });

    CHECK(result.debug_output.find("item: Item") != std::string::npos);
    CHECK(result.debug_output.find("new(Item{field#") != std::string::npos);
    CHECK(result.debug_output.find("drop(item)") != std::string::npos);
    CHECK(result.debug_output.find("child[0]") == std::string::npos);
}

TEST_CASE("driver rejects recursive value types")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << "package main\n"
           "type Node struct { next Node }\n"
           "func main() {}\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "recursive type definition involving `Node`");
}

TEST_CASE("driver requires exactly one valid main function")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << "package main\n"
           "func helper() {}\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message
        == "compilation unit must define exactly one `main` function");
}

TEST_CASE("driver rejects an expression with incompatible operand types")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
func main() {
    value := true + 1
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "arithmetic operators require `int` operands");
}

TEST_CASE("driver rejects non-location assignment targets")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
func main() {
    1 = 2
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "assignment target is not a location");
}

TEST_CASE("semantic diagnostics retain the source span")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Item struct {
    id int
}

func main() {
    item := Item{missing: 1}
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() >= 1);
    CHECK(result.diagnostics.front().message == "unknown structure field `missing`");
    CHECK(result.diagnostics.front().line == 7);
    CHECK(result.diagnostics.front().column > 1);
    CHECK(result.diagnostics.front().source != nullptr);
    CHECK(result.diagnostics.front().span.has_value());
}

TEST_CASE("driver rejects use after Owned move")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Item struct {
    id int
}

func main() {
    first := new(Item{id: 1})
    second := first
    value := first.id
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "use of moved value `first`");
}

TEST_CASE("driver rejects use after explicit drop")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Item struct {
    id int
}

func main() {
    item := new(Item{id: 1})
    drop(item)
    value := item.id
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "use of dropped value `item`");
}

TEST_CASE("driver consumes an Owned value receiver")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Item struct {
    id int
}

func (item Item) Consume() int {
    return item.id
}

func main() {
    item := new(Item{id: 1})
    item.Consume()
    value := item.id
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "use of moved value `item`");
}

TEST_CASE("if merge marks an Owner consumed when one path drops it")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Item struct {
    id int
}

func main() {
    item := new(Item{id: 1})
    if true {
        drop(item)
    } else {
        value := item.id
    }
    value := item.id
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "use of moved value `item`");
}

TEST_CASE("Borrow return summaries preserve caller dependencies")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Item struct { id int }

func identity(item &Item) &Item {
    return item
}

func main() {
    item := new(Item{id: 1})
    view := identity(item)
    item.id = 2
    value := view.id
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "assignment conflicts with an active Borrow");
}

TEST_CASE("implicit mutable call arguments preserve Borrow exclusivity")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Item struct { id int }

func updateBoth(first &mut Item, second &mut Item) {}

func main() {
    item := new(Item{id: 1})
    updateBoth(item, item)
}

)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "call arguments contain conflicting Borrows");
}

TEST_CASE("explicit Borrow expressions initialize typed and inferred locals")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Item struct { id int }

func read(item &Item) int { return item.id }
func write(item &mut Item) { item.id = 2 }
func acceptNumber(value &int) {}

func main() {
    item := new(Item{id: 1})
    var shared &Item = &item
    value := read(shared)
    inferred := &item
    value2 := read(inferred)
    var mutable &mut Item = &mut item
    write(mutable)
    number := 7
    numberView := &number
    acceptNumber(numberView)
    acceptNumber(number)
    print(value)
    print(value2)
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    CHECK(result.success);
}

TEST_CASE("mutable Borrow reborrows as shared for locals and calls")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type User struct { id int }
func read(user &User) int { return user.id }
func bump(user &mut User) { user.id = user.id + 1 }
func accept[T](value &T) {}
func (user &User) ID() int { return user.id }
func (user &mut User) Bump() { user.id = user.id + 1 }

func main() {
    user := new(User{id: 1})
    u := &mut user
    var uu &User = u
    print(read(uu))
    bump(u)
    print(read(u))
    uu = u
    print(read(uu))
    bump(u)
    print(read(u))
    accept(u)
    print(u.ID())
    u.Bump()
    print(u.ID())
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .output = package.path() / "reborrow-program",
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \""
        + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(std::istreambuf_iterator<char> { stream },
        std::istreambuf_iterator<char> { });
    CHECK(actual == "1\n2\n2\n3\n3\n4\n");
}

TEST_CASE("a live shared reborrow blocks a mutable reborrow")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type User struct { id int }
func read(user &User) int { return user.id }
func bump(user &mut User) { user.id = user.id + 1 }

func main() {
    user := new(User{id: 1})
    u := &mut user
    var view &User = u
    bump(u)
    print(read(view))
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });
    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "Borrow conflicts with an active Borrow");
}

TEST_CASE("addr returns a raw pointer to a structure location")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Item struct { id int }
func main() {
    item := new(Item{id: 7})
    pointer := addr(item)
    print((*pointer).id)
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .output = package.path() / "addr-program",
        .check_unsafe = true,
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \""
        + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(std::istreambuf_iterator<char> { stream },
        std::istreambuf_iterator<char> { });
    CHECK(actual == "7\n");
}

TEST_CASE("Borrow fields preserve their source dependency")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Item struct { id int }
type View struct { item &Item }
func identity(item &Item) &Item { return item }

func main() {
    item := new(Item{id: 1})
    view := new(View{item: identity(item)})
    item.id = 2
    value := view.item.id
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "assignment conflicts with an active Borrow");
}

TEST_CASE("generic Borrow return summaries survive concrete substitution")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Item struct { id int }

func identity[T](value T) T {
    return value
}

func main() {
    item := new(Item{id: 1})
    view := identity[&Item](item)
    item.id = 2
    value := view.id
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "assignment conflicts with an active Borrow");
}

TEST_CASE("Borrow return summaries retain branch guards and source parameters")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Item struct { id int }

func choose(condition bool, first &Item, second &Item) &Item {
    if condition {
        return first
    } else {
        return second
    }
}

func main() {
    item := new(Item{id: 1})
    view := choose(true, item, item)
    print(view.id)
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .emit = ryo::compiler::EmitKind::LlvmIr,
        .emit_mir = { ryo::compiler::MirDumpStage::Borrow },
        .emit_mir_requested = true,
    });

    REQUIRE(result.success);
    CHECK(result.debug_output.find("param#1 when edges=#") != std::string::npos);
    CHECK(result.debug_output.find("param#2 when edges=#") != std::string::npos);
}

TEST_CASE("Borrow return summaries reject local sources")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Item struct { id int }

func invalid() &Item {
    item := new(Item{id: 1})
    return identity(item)
}
func identity(item &Item) &Item { return item }

func main() {}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message
        == "returned Borrow depends on a local or Owned parameter");
}

TEST_CASE("Drop effect analysis rejects allocation and recursive destruction")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Item struct { id int }

func (item &mut Item) Drop() {
    nested := new(Item{id: 2})
}

func main() {
    item := new(Item{id: 1})
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 2);
    CHECK(result.diagnostics.front().message
        == "Drop method has forbidden transitive effects");
    CHECK(result.diagnostics.back().message == "Drop call graph contains a cycle");
}

TEST_CASE("check-unsafe rejects an untraceable raw pointer")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Item struct { id int }

func read(pointer *Item) int {
    return (*pointer).id
}

func main() {}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .check_unsafe = true,
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "-check-unsafe cannot trace the raw-pointer source");
}

TEST_CASE("check-unsafe rejects raw-pointer access overlapping a Borrow")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Item struct { id int }

func main() {
    item := new(Item{id: 1})
    var view &Item = &item
    pointer := addr(item)
    value := (*pointer).id
    value2 := view.id
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .check_unsafe = true,
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message
        == "-check-unsafe cannot prove raw-pointer access is Borrow-compatible");
}

TEST_CASE("driver rejects divergent Owner state at a while back edge")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Item struct {
    id int
}

func main() {
    item := new(Item{id: 1})
    while true {
        drop(item)
    }
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "Owner state differs across a `while` back edge");
}

TEST_CASE("driver reports lexical errors before the frontend boundary")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << "package main\nfunc main() { @ }\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .output = package.path() / "out",
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().line == 2);
    CHECK(result.diagnostics.front().column == 15);
    CHECK(result.diagnostics.front().message == "invalid character in source");
}

TEST_CASE("parser reports a missing block delimiter")
{
    const auto lexed = ryo::compiler::Lexer { }.lex(
        "package main\nfunc main() { return\n");

    REQUIRE(lexed.diagnostics.empty());
    const auto parsed = ryo::compiler::parse(lexed.tokens);
    REQUIRE(parsed.diagnostics.size() == 1);
    CHECK(parsed.diagnostics.front().message == "expected `}`");
}

TEST_CASE("Owned field moves are rejected")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Child struct { value int }
type Parent struct { child Child }

func main() {
    parent := new(Parent{child: new(Child{value: 1})})
    child := parent.child
    drop(child)
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
    });

    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "partial moves are not allowed");
}

TEST_CASE("MIR lowering drives LLVM ABI classification")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Big struct { a int; b int; c int }
func (Big) Copy() {}

func read(value &Big) int { return value.a }
func write(value &mut Big, item int) { value.a = item }
func consume(value Big) int { return value.a }
func make() Big { return Big{a: 1, b: 2, c: 3} }
func transform(value Big) Big { return value }

func main() {
    item := make()
    value := read(item)
    write(item, value)
    result := consume(item)
    transformed := transform(item)
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .emit = ryo::compiler::EmitKind::LlvmIr,
        .opt_level = ryo::compiler::OptLevel::O0,
    });

    REQUIRE(result.success);
    CHECK(result.debug_output.find("ptr readonly") != std::string::npos);
    CHECK(result.debug_output.find("ptr noalias") != std::string::npos);
    CHECK(result.debug_output.find("ptr byval(") != std::string::npos);
    CHECK(result.debug_output.find("ptr sret(") != std::string::npos);
}

TEST_CASE("LLVM lowering preserves Copy enum layout and switch semantics")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Choice enum { Number(int); Empty }
func (Choice) Copy() {}

func inspect(value Choice) int {
    switch value {
    case Choice.Number(number):
        return number
    case Choice.Empty:
        return 0
    }
}

func main() {
    choice := Choice.Number(7)
    result := inspect(choice)
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .emit = ryo::compiler::EmitKind::LlvmIr,
        .opt_level = ryo::compiler::OptLevel::O0,
    });

    REQUIRE(result.success);
    CHECK(result.debug_output.find("%ryo.storage.") != std::string::npos);
    CHECK(result.debug_output.find("{ [0 x i64], [8 x i8] }") != std::string::npos);
    CHECK(result.debug_output.find("[8 x i8]") != std::string::npos);
    CHECK(result.debug_output.find("load i64, ptr %enum.payload.address, align 8")
        != std::string::npos);
    CHECK(result.debug_output.find("call i64") != std::string::npos);
}

TEST_CASE("LLVM lowering promotes stack Owned values at ABI boundaries")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Item struct { value int }

func make() Item {
    return Item{value: 7}
}

func consume(item Item) int {
    return item.value
}

func main() {
    stack_value := Item{value: 1}
    first := consume(stack_value)
    second := make()
    result := consume(second)
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .emit = ryo::compiler::EmitKind::LlvmIr,
        .opt_level = ryo::compiler::OptLevel::O0,
    });

    REQUIRE(result.success);
    CHECK(result.debug_output.find("define internal i64") != std::string::npos);
    CHECK(result.debug_output.find("ptr sret") != std::string::npos);
    CHECK(result.debug_output.find("call ptr @ryo_alloc") != std::string::npos);
}

TEST_CASE("LLVM ABI classification follows the selected target ABI")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Pair struct { left int; right int }
func (Pair) Copy() {}
func take(value Pair) int { return value.left }
func main() {
    pair := Pair{left: 1, right: 2}
    result := take(pair)
}
)ryo";

    const auto arm64 = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .emit = ryo::compiler::EmitKind::LlvmIr,
        .opt_level = ryo::compiler::OptLevel::O0,
        .target_triple = "aarch64-apple-macosx",
    });
    REQUIRE(arm64.success);
    CHECK(arm64.debug_output.find("define internal i64 @ryo_fn_1(%ryo.storage.")
        != std::string::npos);
    CHECK(arm64.debug_output.find("byval(%ryo.storage.") == std::string::npos);

    const auto windows = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .emit = ryo::compiler::EmitKind::LlvmIr,
        .opt_level = ryo::compiler::OptLevel::O0,
        .target_triple = "x86_64-pc-windows-msvc",
    });
    REQUIRE(windows.success);
    CHECK(windows.debug_output.find("define internal i64 @ryo_fn_1(ptr byval(%ryo.storage.")
        != std::string::npos);

    const auto sysv = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .emit = ryo::compiler::EmitKind::LlvmIr,
        .opt_level = ryo::compiler::OptLevel::O0,
        .target_triple = "x86_64-unknown-linux-gnu",
    });
    REQUIRE(sysv.success);
    CHECK(sysv.debug_output.find("define internal i64 @ryo_fn_1(%ryo.storage.")
        != std::string::npos);
}

TEST_CASE("LLVM optimization defaults to O3")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
func increment(value int) int { return value + 0 }
func main() { print(increment(41)) }
)ryo";

    const auto unoptimized = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .emit = ryo::compiler::EmitKind::LlvmIr,
        .opt_level = ryo::compiler::OptLevel::O0,
    });
    const auto optimized = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .emit = ryo::compiler::EmitKind::LlvmIr,
    });
    REQUIRE(unoptimized.success);
    REQUIRE(optimized.success);
    CHECK(unoptimized.debug_output.find("add i64") != std::string::npos);
    CHECK(optimized.debug_output.find("define internal i64 @ryo_fn_1")
        == std::string::npos);
}

TEST_CASE("each optimization level compiles and links its runtime")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Item struct { value int }
func main() {
    item := new(Item{value: 7})
    print(item)
    drop(item)
}
)ryo";

    for (const auto level : { ryo::compiler::OptLevel::O0,
             ryo::compiler::OptLevel::O1, ryo::compiler::OptLevel::O2,
             ryo::compiler::OptLevel::O3 }) {
        const auto number = static_cast<int>(level);
        const auto output = package.path() / ("program-O" + std::to_string(number));
        const auto result = ryo::compiler::Driver { }.compile({
            .package_directory = package.path(),
            .output = output,
            .opt_level = level,
        });
        REQUIRE(result.success);
        const auto captured = package.path() / ("output-O" + std::to_string(number));
        const auto command = "\"" + output.string() + "\" > \""
            + captured.string() + "\"";
        REQUIRE(std::system(command.c_str()) == 0);
        std::ifstream stream(captured);
        const std::string actual(std::istreambuf_iterator<char> { stream },
            std::istreambuf_iterator<char> { });
        CHECK(actual == "Item{value: 7}\n");
    }
}

TEST_CASE("zero-sized allocations use a shared aligned address without storage allocation")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(package main
type Empty struct {}
func main() {
    first := new(Empty{})
    second := new(Empty{})
    print(&first)
    print(&second)
    drop(first)
    drop(second)
}
)ryo";

    const auto ir = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .emit = ryo::compiler::EmitKind::LlvmIr,
        .opt_level = ryo::compiler::OptLevel::O0,
    });
    REQUIRE(ir.success);
    CHECK(ir.debug_output.find("inttoptr") != std::string::npos);
    CHECK(ir.debug_output.find("@ryo.zst.") == std::string::npos);
    CHECK(ir.debug_output.find("call ptr @ryo_alloc") == std::string::npos);

    const auto executable = package.path() / "zst-program";
    const auto result = ryo::compiler::Driver { }.compile({
        .package_directory = package.path(),
        .output = executable,
    });
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \""
        + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output);
    const std::string actual(std::istreambuf_iterator<char> { stream },
        std::istreambuf_iterator<char> { });
    const auto first_end = actual.find('\n');
    REQUIRE(first_end != std::string::npos);
    const auto second_end = actual.find('\n', first_end + 1);
    REQUIRE(second_end != std::string::npos);
    const auto first = actual.substr(0, first_end);
    const auto second = actual.substr(first_end + 1, second_end - first_end - 1);
    CHECK(first != "0x0");
    CHECK(second == first);
}
