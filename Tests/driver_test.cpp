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
        path_
            = std::filesystem::temp_directory_path() / ("ryo-driver-test-" + std::to_string(stamp));
        std::filesystem::create_directories(path_);
        std::ofstream(path_ / "ryo.toml") << "name = \"driver-test\"\n";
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

} // namespace

TEST_CASE("print emits structural output without moving its operand")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Inner struct { value i64 }
type Outer struct { child Inner, label string }
type Choice enum { Empty, Item(Inner) }
func show[T](value T) { print(value); }
func relay[T](value T) { show[T](value); }
func main() {
    outer := Outer{child: Inner{value: 7}, label: "a\nb"};
    print(true);
    print(-42);
    print("plain");
    print(outer);
    print(outer);
    print(Choice.Item(Inner{value: 9}));
    print(Choice.Empty);
    result := print(1);
    print(result);
    show(123);
    show(true);
    relay[string]("nested");
    show(Choice.Item(Inner{value: 8}));
}

)ryo";

    const auto executable = package.path() / "print-program";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = executable,
    });
    REQUIRE(result.success);

    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \"" + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual
        == "true\n-42\nplain\n"
           "Outer{child: Inner{value: 7}, label: \"a\\nb\"}\n"
           "Outer{child: Inner{value: 7}, label: \"a\\nb\"}\n"
           "Choice.Item(Inner{value: 9})\nChoice.Empty\n1\n()\n"
           "123\ntrue\nnested\nChoice.Item(Inner{value: 8})\n");
}

TEST_CASE("nil pointer constants lower and compare by address")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << R"ryo(func identity(value *i32) *i32 { return value ;}
func main() {
    first := identity(nil);
    print(first == nil);
    print(nil != first);
}

)ryo";

    const auto executable = package.path() / "nil-program";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = executable,
    });
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \"" + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "true\nfalse\n");
}

TEST_CASE("entry function cannot declare an effect bound")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Ask effect {
    value() i32;
}

func main() uses [Ask] {}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
    });
    CHECK_FALSE(result.success);
    CHECK(std::ranges::any_of(result.diagnostics, [](const auto &diagnostic) {
        return diagnostic.message
            == "entry `main` must have signature `func main()` with no effect clause";
    }));
}

TEST_CASE("extern declarations call the symbol named by the declaration")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << R"ryo(extern func ryo_alloc(size usize, alignment usize) *u8;
extern func ryo_release(pointer *u8);

func main() {
    pointer := ryo_alloc(8, 8);
    print(pointer != nil);
    ryo_release(pointer);
}
)ryo";

    const auto executable = package.path() / "extern-program";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = executable,
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics) {
        diagnostics += diagnostic.file.string() + ":" + std::to_string(diagnostic.line) + ":"
            + std::to_string(diagnostic.column) + ": " + diagnostic.message + "\n";
    }
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    REQUIRE(std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
        == 0);
    std::ifstream stream(output);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "true\n");
}

TEST_CASE("standard allocation returns a matchable slice and releases it")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(import "std/mem";
import "std/result";

type Empty struct {}

func main() {
    {
        allocated := mem.alloc[u32](1);
        switch allocated {
        case result.Result.Ok(items):
            print(items.len);
            mem.free(items);
        case result.Result.Err(discard):
            print("unexpected overflow");
        }

        empty := mem.alloc[u32](0);
        switch empty {
        case result.Result.Ok(items):
            print(items.len);
        case result.Result.Err(discard):
            print("unexpected overflow");
        }

        zero_sized := mem.alloc[Empty](3);
        switch zero_sized {
        case result.Result.Ok(items):
            print(items.len);
            mem.free(items);
        case result.Result.Err(discard):
            print("unexpected overflow");
        }

        overflow := mem.alloc[u64](~usize(0));
        switch overflow {
        case result.Result.Ok(discard):
            print("unexpected product");
        case result.Result.Err(discard):
            print("overflow");
        }
    } with mem.HeapAlloc{};
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "allocation-program",
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics) {
        diagnostics += diagnostic.file.string() + ":" + std::to_string(diagnostic.line) + ":"
            + std::to_string(diagnostic.column) + ": " + diagnostic.message + "\n";
    }
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    REQUIRE(std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
        == 0);
    std::ifstream stream(output);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "1\n0\n3\noverflow\n");
}

TEST_CASE("layout queries take type arguments in ordinary call syntax")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Empty struct {}
type Box[T] struct { value T }
func size[T]() usize { return sizeof(T) ;}
func main() {
    print(sizeof(u32) > 0);
    print(alignof(*u8) > 0);
    print(sizeof([]u8) > 0);
    print(sizeof(Box[u32]) > 0);
    print(size[Empty]() == 0);
}
)ryo";

    const auto executable = package.path() / "layout-queries";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = executable,
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);

    const auto output = package.path() / "output.txt";
    REQUIRE(std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
        == 0);
    std::ifstream stream(output);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "true\ntrue\ntrue\ntrue\ntrue\n");
}

TEST_CASE("pointer casts preserve the address across pointee types")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(func main() {
    value := 7;
    original := &value;
    bytes := ptr_cast[*u8](original);
    restored := ptr_cast[*i64](bytes);
    *restored = 42;
    print(value);
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "pointer-cast-program",
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    REQUIRE(std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
        == 0);
    std::ifstream stream(output);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "42\n");
}

TEST_CASE("a non-suspending with clause preserves its body result")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Handler struct {}
func main() {
    value := 42 with Handler{};
    print(value);
}

)ryo";

    const auto executable = package.path() / "with-program";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = executable,
    });
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \"" + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "42\n");
}

TEST_CASE("slice indexing and fields lower through the backend")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(func read(values []i32, index usize) i32 {
    values[index] = 7;
    return values[index];
}
func length(values []i32) usize { return values.len ;}
func pointer(values []i32) *i32 { return values.ptr ;}
func main() {}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    CHECK(result.success);
}

TEST_CASE("explicit slice construction reads and writes the referenced region")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(func main() {
    value := i32(7);
    items := []i32(&value, usize(1));
    items[0] = 9;
    print(items[0]);
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    CHECK(result.success);
    const auto command = "\"" + result.output_path.string() + "\" > \""
        + (package.path() / "output.txt").string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream output(package.path() / "output.txt");
    const std::string actual(
        std::istreambuf_iterator<char> { output }, std::istreambuf_iterator<char> { });
    CHECK(actual == "9\n");
}

TEST_CASE("zero-sized slice indexing preserves length without object access")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Empty struct {}
func main() {
    value := Empty{};
    items := []Empty(&value, usize(2));
    items[1] = value;
    pointer := &items[1];
    print(items.len);
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \"" + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "2\n");
}

TEST_CASE("one-shot effect dispatch works through a pointer and generic enum")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type User struct {
    id i32,
    name string,
}

type Option[T] enum {
    Some(T),
    None,
}

type Log effect {
    write(message string);
}

type Console struct {}

handler (Console) {
    write(message string) {
        print(message);
        return resume();
    }
}

func getUser(id i32) Option[User] {
    if id == 42 {
        return Option.Some(User{id: id, name: "Mark Wang"});
    } else {
        return Option.None;
    }
}

func main() {
    user := getUser(42);
    if user case Option.Some(user) {
        printName(&user) with {
            Console{}
        };
    } else if user case Option.None {
        print("missing");
    }
}

func printName(user *User) uses [Log] {
    Log.write(user.name);
}
)ryo";

    const auto executable = package.path() / "effect-program";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = executable,
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \"" + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "Mark Wang\n");
}

TEST_CASE("effect return values resume into the suspended computation")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Ask effect { value() i64; }
type Answer struct { number i64 }
handler (h Answer) {
    value() {
    supplied := resume(h.number);
    return supplied + 1;
    }
}
func read() i64 uses [Ask] { return Ask.value() * 10 ;}
func main() { print(read() with { Answer{number: 41} }); }
)ryo";
    const auto executable = package.path() / "answer-program";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = executable,
    });
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    REQUIRE(std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
        == 0);
    std::ifstream stream(output);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "411\n");
}

TEST_CASE("an effect performed by its handler reaches the outer handler")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Ask effect { value() i64; }
type Outer struct {}
type Inner struct {}
handler (Outer) { value() { return resume(40) ;} }
handler (Inner) {
    value() {
    supplied := Ask.value();
    return resume(supplied + 2);
    }
}
func read() i64 uses [Ask] { return Ask.value() ;}
func main() {
    print({
        read() with Inner{};
    } with Outer{});
}
)ryo";
    const auto executable = package.path() / "nested-effect-program";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = executable,
    });
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    REQUIRE(std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
        == 0);
    std::ifstream stream(output);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "42\n");
}

TEST_CASE("a tail resume preserves an operation result distinct from the handle result")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Ask effect { value() i64; }
type Answer struct {}
handler (Answer) { value() { return resume(41); } }
func compute() string uses [Ask] {
    number := Ask.value();
    print(number);
    return "done";
}
func main() { print(compute() with Answer{}); }
)ryo";
    const auto executable = package.path() / "distinct-effect-results";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = executable,
    });
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    REQUIRE(std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
        == 0);
    std::ifstream stream(output);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "41\ndone\n");
}

TEST_CASE("continuations preserve sequential effects and branch state")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Ask effect { value() i64; }
type Answer struct { number i64 }
handler (a Answer) { value() { return resume(a.number); } }
func calculate(flag bool) i64 uses [Ask] {
    first := Ask.value();
    second := Ask.value();
    if flag { return first + second; }
    return first - second;
}
func relay(flag bool) i64 uses [Ask] { return calculate(flag) * 2; }
func main() {
    print(relay(true) with Answer{number: 7});
    print(relay(false) with Answer{number: 7});
}
)ryo";
    const auto executable = package.path() / "control-flow-effects";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = executable,
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    REQUIRE(std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
        == 0);
    std::ifstream stream(output);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "28\n0\n");
}

TEST_CASE("continuations handle repeated suspension and nested invocations")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Ask effect { value() i64; }
type Answer struct { number i64 }
handler (a Answer) {
    value() {
    continued := resume(a.number);
    return continued + 1;
    }
}
func repeated() i64 uses [Ask] {
    var total i64 = 0;
    var index i64 = 0;
    while index < 3 {
        total = total + Ask.value();
        index = index + 1;
    }
    return total;
}
func nested() i64 uses [Ask] { return Ask.value() + Ask.value(); }
func main() {
    print(repeated() with Answer{number: 2});
    print(nested() with Answer{number: 3});
}
)ryo";
    const auto executable = package.path() / "repeated-effects";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = executable,
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    REQUIRE(std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
        == 0);
    std::ifstream stream(output);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "9\n8\n");
}

TEST_CASE("nested effect results use the enclosing handle type")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Ask effect { value() i64; }
type Answer struct {}
handler (Answer) {
    value() {
    completed := resume(2);
    return completed;
    }
}
func calculate() i64 uses [Ask] { return Ask.value() + Ask.value(); }
func main() {
    result := {
        print(calculate());
        "done";
    } with Answer{};
    print(result);
}
)ryo";
    const auto executable = package.path() / "different-result-types";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = executable,
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    REQUIRE(std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
        == 0);
    std::ifstream stream(output);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "4\ndone\n");
}

TEST_CASE("recursive calls resume before a handler computes its final result")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Ask effect { value() i64; }
type Answer struct { number i64 }

handler (a Answer) {
    value() {
    completed := resume(a.number);
    print("resumed");
    return completed + 1;
    }
}

func descend(depth i64) i64 uses [Ask] {
    if depth == 0 {
        return Ask.value();
    }
    return descend(depth - 1) + 1;
}

func main() {
    result := descend(3) with Answer{number: 40};
    print(result);
}
)ryo";
    const auto executable = package.path() / "recursive-effect-program";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = executable,
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    REQUIRE(std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
        == 0);
    std::ifstream stream(output);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "resumed\n44\n");
}

TEST_CASE("a resumed effect preserves if-case payload bindings")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Choice[T] enum { Some(T), None }
type Ask effect { value() i64; }
type Answer struct {}

handler (h Answer) {
    value() {
    return resume(1);
    }
}

func read() i64 uses [Ask] {
    return Ask.value();
}

func makeChoice() Choice[i64] {
    return Choice.Some(7);
}

func main() {
    print(read() with Answer{});
    choice := makeChoice();
    if choice case Choice.Some(value) {
        print(value);
    } else if choice case Choice.None {
        print(0);
    }
}
)ryo";
    const auto executable = package.path() / "resumed-enum-program";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = executable,
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    REQUIRE(std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
        == 0);
    std::ifstream stream(output);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "1\n7\n");
}

TEST_CASE("print preserves empty and long formatted strings")
{
    TemporaryPackage package;
    const std::string long_text(10000, 'x');
    std::ofstream(package.path() / "main.ryo") << "type Box struct { value string }\n"
                                                  "func main() {\n"
                                                  "    print(\"\");\n"
                                                  "    value := \""
                                               << long_text
                                               << "\";\n"
                                                  "    print(value);\n"
                                                  "    print(Box{value: value});\n"
                                                  "}\n";

    const auto executable = package.path() / "print-long-string";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = executable,
    });
    REQUIRE(result.success);

    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \"" + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    std::string expected = "\n";
    expected += long_text;
    expected += "\nBox{value: \"";
    expected += long_text;
    expected += "\"}\n";
    CHECK(actual == expected);
}

TEST_CASE("monomorphization emits only functions reachable from main")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(func main() {}
func unreachable(value i64) i64 { return value ;}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .emit = ryo::compiler::EmitKind::LlvmIr,
        .opt_level = ryo::compiler::OptLevel::O0,
    });

    REQUIRE(result.success);
    CHECK(result.debug_output.find("unreachable") == std::string::npos);
}

TEST_CASE("qualified enum variants use inferred arguments and type aliases")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Maybe[T] enum { None, Some(T) }
type IntMaybe = Maybe[i64];
type GenericMaybe[T] = Maybe[T];
func some(value i64) Maybe[i64] { return Maybe.Some(value) ;}
func empty() Maybe[i64] { return Maybe.None ;}
func main() {
    print(some(7));
    inferred := Maybe.Some(11);
    print(inferred);
    second := IntMaybe.Some(9);
    print(second);
    print(Maybe[i64].None);
    print(IntMaybe.None);
    print(GenericMaybe[i64].None);
    print(empty());
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "enum-program",
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += std::to_string(diagnostic.line) + ":" + std::to_string(diagnostic.column)
            + " " + diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \"" + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual
        == "Maybe.Some(7)\nMaybe.Some(11)\nMaybe.Some(9)\n"
           "Maybe.None\nMaybe.None\nMaybe.None\nMaybe.None\n");
}

TEST_CASE("a local name takes precedence over an enum type in a selector")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Choice enum { Value }
type Box struct { Value i64 }
func main() {
    Choice := Box{Value: 4};
    print(Choice.Value);
}
)ryo";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "selector-program",
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += std::to_string(diagnostic.line) + ":" + std::to_string(diagnostic.column)
            + " " + diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \"" + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "4\n");
}

TEST_CASE("switch payload binding preserves the scrutinee after matching")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Option[T] enum { Some(T), None }
type User struct { id i64, name string }
func getUser(id i64) Option[User] {
    if id > 0 {
        return Option.Some(User{id: id, name: "Alice"});
    } else {
        return Option.None;
    }
}
func show(choice Option[User]) {
    switch choice {
    case Option.Some(user):
        print(user.name);
    case Option.None:
        print(choice);
        print("missing");
    }
}
func main() {
    show(getUser(1));
    show(getUser(0));
}
)ryo";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "switch-program",
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += std::to_string(diagnostic.line) + ":" + std::to_string(diagnostic.column)
            + " " + diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \"" + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "Alice\nOption.None\nmissing\n");
}

TEST_CASE("if case binds payloads and continues matching the enum")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type User struct { id i64, name string }
type Option[T] enum { Some(T), None }

func getUser(id i64) Option[User] {
    if id > 0 {
        return Option.Some(User{id: id, name: "Mark Wang"});
    } else {
        return Option.None;
    }
}

func printName(user User) { print(user.name); }

func main() {
    user := getUser(42);
    if user case Option.Some(value) {
        printName(value);
    } else if user case Option.None {
        print("missing");
    }
    missing := getUser(0);
    if missing case Option.Some(value) {
        printName(value);
    } else if missing case Option.None {
        print("missing");
    }
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "if-case-program",
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += std::to_string(diagnostic.line) + ":" + std::to_string(diagnostic.column)
            + " " + diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \"" + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "Mark Wang\nmissing\n");
}

TEST_CASE("if case and switch can inspect the same enum")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Item struct { id i64 }
type Choice enum { Number(i64), Object(Item) }

func inspect(choice Choice) {
    if choice case Choice.Number(number) {
        print(number);
    }
    switch choice {
    case Choice.Number(number):
        print(number);
    case Choice.Object(item):
        print(item.id);
    }
}

func main() {
    inspect(Choice.Number(3));
    inspect(Choice.Object(Item{id: 9}));
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "if-case-copy-program",
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += std::to_string(diagnostic.line) + ":" + std::to_string(diagnostic.column)
            + " " + diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \"" + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "3\n3\n9\n");
}

TEST_CASE("switch accepts an explicit payload discard")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Item struct { id i64 }
type Option[T] enum { Some(T), None }

func main() {
    user := Option.Some(Item{id: 7});
    switch user {
    case Option.Some(discard):
        print("discarded");
    case Option.None:
        print("missing");
    }
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "discard-program",
    });
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \"" + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "discarded\n");
}

TEST_CASE("driver rejects a missing project directory")
{
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = "/tmp/ryo-package-that-does-not-exist",
        .output = "/tmp/ryo-output",
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "project directory does not exist");
}

TEST_CASE("driver rejects an entry module without source files")
{
    TemporaryPackage package;
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "out",
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message
        == "entry module contains no non-hidden .ryo source files");
}

TEST_CASE("driver requires a project name in ryo.toml")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "ryo.toml") << "version = \"0.1.0\"\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "out",
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "ryo.toml must define a non-empty `name` string");
}

TEST_CASE("standalone mode treats the selected directory as root and import root")
{
    TemporaryPackage package;
    std::filesystem::create_directories(package.path() / "nested");
    std::filesystem::create_directories(package.path() / "nested" / "math");
    std::ofstream(package.path() / "nested" / "main.ryo") << R"ryo(import "math";
func main() { print(math.value()); }
)ryo";
    std::ofstream(package.path() / "nested" / "math" / "math.ryo")
        << "func value() i64 { return 73; }\n";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path() / "nested",
        .output = package.path() / "standalone-program",
    });

    REQUIRE(result.success);
    const auto output = package.path() / "standalone-output.txt";
    REQUIRE(std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
        == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "73\n");
}

TEST_CASE("driver builds a project without ryo.toml")
{
    TemporaryPackage package;
    std::filesystem::remove(package.path() / "ryo.toml");
    std::ofstream(package.path() / "main.ryo") << "func main() {}\n";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "standalone-program",
    });

    CHECK(result.success);
}

TEST_CASE("driver reports declaration errors after parsing")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << "type Item struct { id i64, id bool }\n"
                                                  "func main() {}\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "duplicate structure field `id`");
}

TEST_CASE("HIR dump shows resolved semantic operations")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Item struct { id i64 }
func main() {
    item := Item{id: 1};
    print(item);
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .emit_hir = true,
    });

    CHECK(result.debug_output.find("item: Item") != std::string::npos);
    CHECK(result.debug_output.find("Item{field#") != std::string::npos);
    CHECK(result.debug_output.find("child[0]") == std::string::npos);
}

TEST_CASE("driver rejects recursive value types")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << "type Node struct { next Node }\n"
                                                  "func main() {}\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "recursive type definition involving `Node`");
}

TEST_CASE("driver requires exactly one valid main function")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << "func helper() {}\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message
        == "compilation unit must define exactly one `main` function");
}

TEST_CASE("driver rejects an expression with incompatible operand types")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(func main() {
    value := true + 1;
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message
        == "arithmetic operands must have the same integer type");
}

TEST_CASE("driver rejects non-location assignment targets")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(func main() {
    1 = 2;
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "assignment target is not a location");
}

TEST_CASE("semantic diagnostics retain the source span")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Item struct {
    id i64,
}

func main() {
    item := Item{missing: 1};
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() >= 1);
    CHECK(result.diagnostics.front().message == "unknown structure field `missing`");
    CHECK(result.diagnostics.front().line == 6);
    CHECK(result.diagnostics.front().column > 1);
    CHECK(result.diagnostics.front().source != nullptr);
    CHECK(result.diagnostics.front().span.has_value());
}

TEST_CASE("address-of returns a pointer to a structure location")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Item struct { id i64 }
func main() {
    value := 7;
    pointer := &value;
    print(*pointer);
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "address-program",
        .check_unsafe = true,
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += std::to_string(diagnostic.line) + ":" + std::to_string(diagnostic.column)
            + " " + diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \"" + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "7\n");
}

TEST_CASE("address-of structure literals creates writable temporaries")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Cell struct { value i64 }
type Empty struct {}
func next(counter *i64) i64 {
    *counter = *counter + 1;
    return *counter;
}
func Cell.read(self *Cell) i64 { return self.value; }
func main() {
    counter := i64(0);
    i := 0;
    while i < 2 {
        cell := &Cell{value: next(&counter)};
        cell.value = cell.value + 10;
        print(cell.read());
        i = i + 1;
    }
    print(counter);
    print((&Cell{value: 7}).read());
    empty := &Empty{};
    print(empty == nil);
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "temporary-program",
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += std::to_string(diagnostic.line) + ":" + std::to_string(diagnostic.column)
            + " " + diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \"" + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "11\n12\n2\n7\nfalse\n");
}

TEST_CASE("pointer dereference field access preserves neighboring fields")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type User struct { id i64, name i64 }
func main() {
    user := User{id: 7, name: 9};
    pointer := &user;
    (*pointer).name = 42;
    print((*pointer).id);
    print((*pointer).name);
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "pointer-field-program",
    });
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \"" + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "7\n42\n");
}

TEST_CASE("pointer field selection automatically dereferences nested pointers")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type User struct { age i64 }
func main() {
    user := User{age: 7};
    first := &user;
    second := &first;
    third := &second;
    third.age = 42;
    print(user.age);
    print((**third).age);
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "nested-pointer-field-program",
    });
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \"" + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "42\n42\n");
}

TEST_CASE("pointer equality compares the pointed-to addresses")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(func main() {
    value := 7;
    first := &value;
    second := &value;
    print(first == second);
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "pointer-equality-program",
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \"" + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "true\n");
}

TEST_CASE("driver reports lexical errors before the frontend boundary")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << "func main() { @ }\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "out",
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().line == 1);
    CHECK(result.diagnostics.front().column == 15);
    CHECK(result.diagnostics.front().message == "invalid character in source");
}

TEST_CASE("parser reports a missing block delimiter")
{
    const auto lexed = ryo::compiler::Lexer { }.lex("func main() { return;\n");

    REQUIRE(lexed.diagnostics.empty());
    const auto parsed = ryo::compiler::parse(lexed.tokens);
    REQUIRE(parsed.diagnostics.size() == 1);
    CHECK(parsed.diagnostics.front().message == "expected `}`");
}

TEST_CASE("MIR lowering classifies value parameters and returns")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Big struct { a i64, b i64, c i64 }
func consume(value Big) i64 { return value.a ;}
func make() Big { return Big{a: 1, b: 2, c: 3}; }
func transform(value Big) Big { return value ;}

func main() {
    item := make();
    value := item.a;
    item.a = value;
    result := consume(item);
    transformed := transform(item);
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .emit = ryo::compiler::EmitKind::LlvmIr,
        .opt_level = ryo::compiler::OptLevel::O0,
    });

    REQUIRE(result.success);
    CHECK(result.debug_output.find("ptr byval(") != std::string::npos);
    CHECK(result.debug_output.find("ptr sret(") != std::string::npos);
}

TEST_CASE("LLVM lowering preserves enum layout and switch semantics")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Choice enum { Number(i64), Empty }
func inspect(value Choice) i64 {
    switch value {
    case Choice.Number(number):
        return number;
    case Choice.Empty:
        return 0;
    }
}

func main() {
    choice := Choice.Number(7);
    result := inspect(choice);
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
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

TEST_CASE("LLVM lowering lowers aggregate values at ABI boundaries")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Item struct { value i64 }

func make() Item {
    return Item{value: 7};
}

func consume(item Item) i64 {
    return item.value;
}

func main() {
    stack_value := Item{value: 1};
    first := consume(stack_value);
    second := make();
    result := consume(second);
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .emit = ryo::compiler::EmitKind::LlvmIr,
        .opt_level = ryo::compiler::OptLevel::O0,
    });

    REQUIRE(result.success);
    CHECK(result.debug_output.find("define internal i64") != std::string::npos);
    CHECK(result.debug_output.find("@ryo_fn_") != std::string::npos);
    CHECK(result.debug_output.find("call ptr @ryo_alloc") == std::string::npos);
}

TEST_CASE("LLVM ABI classification follows the selected target ABI")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Pair struct { left i64, right i64 }
func take(value Pair) i64 { return value.left ;}
func main() {
    pair := Pair{left: 1, right: 2};
    result := take(pair);
}
)ryo";

    const auto arm64 = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .emit = ryo::compiler::EmitKind::LlvmIr,
        .opt_level = ryo::compiler::OptLevel::O0,
        .target_triple = "aarch64-apple-macosx",
    });
    REQUIRE(arm64.success);
    CHECK(arm64.debug_output.find("define internal i64 @ryo_fn_") != std::string::npos);

    const auto windows = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .emit = ryo::compiler::EmitKind::LlvmIr,
        .opt_level = ryo::compiler::OptLevel::O0,
        .target_triple = "x86_64-pc-windows-msvc",
    });
    REQUIRE(windows.success);
    CHECK(windows.debug_output.find("define internal i64 @ryo_fn_") != std::string::npos);

    const auto sysv = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .emit = ryo::compiler::EmitKind::LlvmIr,
        .opt_level = ryo::compiler::OptLevel::O0,
        .target_triple = "x86_64-unknown-linux-gnu",
    });
    REQUIRE(sysv.success);
    CHECK(sysv.debug_output.find("define internal i64 @ryo_fn_") != std::string::npos);
}

TEST_CASE("LLVM optimization defaults to O3")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << R"ryo(func increment(value i64) i64 { return value + 0 ;}
func main() { print(increment(41)); }
)ryo";

    const auto unoptimized = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .emit = ryo::compiler::EmitKind::LlvmIr,
        .opt_level = ryo::compiler::OptLevel::O0,
    });
    const auto optimized = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .emit = ryo::compiler::EmitKind::LlvmIr,
    });
    REQUIRE(unoptimized.success);
    REQUIRE(optimized.success);
    CHECK(unoptimized.debug_output.find("add i64") != std::string::npos);
    CHECK(optimized.debug_output.find("define internal i64 @ryo_fn_1") == std::string::npos);
}

TEST_CASE("statically selected effect handlers lower without dispatch indirection")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Ask effect { value() i64; }
type Answer struct { number i64 }

handler (h Answer) {
    value() {
    return resume(h.number);
    }
}

func main() {
    print(Ask.value() with Answer{number: 7});
}
)ryo";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .emit = ryo::compiler::EmitKind::LlvmIr,
    });
    REQUIRE(result.success);
    CHECK(result.debug_output.find("effect.dispatch.operation") == std::string::npos);

    const auto executable = package.path() / "static-effect-program";
    const auto linked = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = executable,
    });
    REQUIRE(linked.success);
    const auto output = package.path() / "output.txt";
    REQUIRE(std::system(
                ("\"" + linked.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
        == 0);
    std::ifstream stream(output);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "7\n");
}

TEST_CASE("each optimization level compiles and links its runtime")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Item struct { value i64 }
func main() {
    item := Item{value: 7};
    print(item);
}
)ryo";

    for (const auto level : { ryo::compiler::OptLevel::O0, ryo::compiler::OptLevel::O1,
             ryo::compiler::OptLevel::O2, ryo::compiler::OptLevel::O3 }) {
        const auto number = static_cast<int>(level);
        const auto output = package.path() / ("program-O" + std::to_string(number));
        const auto result = ryo::compiler::Driver { }.compile({
            .project_directory = package.path(),
            .output = output,
            .opt_level = level,
        });
        REQUIRE(result.success);
        const auto captured = package.path() / ("output-O" + std::to_string(number));
        const auto command = "\"" + output.string() + "\" > \"" + captured.string() + "\"";
        REQUIRE(std::system(command.c_str()) == 0);
        std::ifstream stream(captured);
        const std::string actual(
            std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
        CHECK(actual == "Item{value: 7}\n");
    }
}

TEST_CASE("zero-sized values lower without runtime allocation")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Empty struct {}
func main() {
    first := Empty{};
    second := first;
    print(first);
    print(second);
}
)ryo";

    const auto ir = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .emit = ryo::compiler::EmitKind::LlvmIr,
        .opt_level = ryo::compiler::OptLevel::O0,
    });
    REQUIRE(ir.success);
    CHECK(ir.debug_output.find("inttoptr") == std::string::npos);
    CHECK(ir.debug_output.find("@ryo.zst.") == std::string::npos);
    CHECK(ir.debug_output.find("call ptr @ryo_alloc") == std::string::npos);

    const auto executable = package.path() / "zst-program";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = executable,
    });
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \"" + output.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream stream(output);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    const auto first_end = actual.find('\n');
    REQUIRE(first_end != std::string::npos);
    const auto second_end = actual.find('\n', first_end + 1);
    REQUIRE(second_end != std::string::npos);
    CHECK(actual == "Empty{}\nEmpty{}\n");
}

TEST_CASE("module imports resolve qualified types and functions")
{
    TemporaryPackage package;
    std::filesystem::create_directories(package.path() / "math");
    std::ofstream(package.path() / "main.ryo") << R"ryo(import "math" as m;
func main() {
    point := m.Point{x: 20};
    print(m.add(point.x, 22));
    choice := m.Option[i64].Some(point.x);
    switch choice {
    case m.Option[i64].Some(value): print(value);
    case m.Option[i64].None: print(0);
    }
}

)ryo";
    std::ofstream(package.path() / "math" / "point.ryo") << R"ryo(type Point struct { x i64 }
type Option[T] enum { Some(T), None }
func add(a i64, b i64) i64 { return a + b ;}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "module-program",
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    REQUIRE(std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
        == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "42\n20\n");
}

TEST_CASE("qualified generic enum payloadless variants use contextual type arguments")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(import "std/option";

func value() option.Option[i32] {
    return option.Option.None;
}

func main() {
    item := value();
    if item case option.Option.Some(value) {
        print(value);
    } else if item case option.Option.None {
        print("none");
    }
}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "option-context-program",
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
}

TEST_CASE("entry modules compile independently and resolve imports from the project root")
{
    TemporaryPackage package;
    std::filesystem::create_directories(package.path() / "server");
    std::filesystem::create_directories(package.path() / "shared");
    std::ofstream(package.path() / "main.ryo") << "func main() {}\n";
    std::ofstream(package.path() / "server" / "main.ryo") << R"ryo(import "shared";
func main() { print(shared.value()); }
)ryo";
    std::ofstream(package.path() / "shared" / "shared.ryo") << "func value() i64 { return 73; }\n";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .entry_module = "server",
        .output = package.path() / "server-program",
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "server-output.txt";
    REQUIRE(std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
        == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "73\n");
}

TEST_CASE("same-named declarations remain distinct across imported modules")
{
    TemporaryPackage package;
    std::filesystem::create_directories(package.path() / "left");
    std::filesystem::create_directories(package.path() / "right");
    std::ofstream(package.path() / "main.ryo") << R"ryo(import "left" as l;
import "right" as r;
func main() {
    left := l.Item{value: 20};
    right := r.Item{value: 22};
    print(l.read(left) + r.read(right));
}
)ryo";
    std::ofstream(package.path() / "left" / "item.ryo") << R"ryo(type Item struct { value i64 }
func read(item Item) i64 { return item.value; }
)ryo";
    std::ofstream(package.path() / "right" / "item.ryo") << R"ryo(type Item struct { value i64 }
func read(item Item) i64 { return item.value; }
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "same-name-program",
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "same-name-output.txt";
    REQUIRE(std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
        == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "42\n");
}

TEST_CASE("an imported module may define an ordinary main function")
{
    TemporaryPackage package;
    std::filesystem::create_directories(package.path() / "worker");
    std::ofstream(package.path() / "main.ryo") << R"ryo(import "worker";
func main() { worker.main(42); }
)ryo";
    std::ofstream(package.path() / "worker" / "worker.ryo")
        << R"ryo(func main(value i64) { print(value); }
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "module-main-program",
    });
    REQUIRE(result.success);
    const auto output = package.path() / "module-main-output.txt";
    REQUIRE(std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
        == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "42\n");
}

TEST_CASE("private declarations are inaccessible from another module")
{
    TemporaryPackage package;
    std::filesystem::create_directories(package.path() / "data");
    std::ofstream(package.path() / "main.ryo") << R"ryo(import "data" as d;
func main() { d.Secret{}; }
)ryo";
    std::ofstream(package.path() / "data" / "secret.ryo") << R"ryo(private type Secret struct {}
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
    });
    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message
        == "private type cannot be constructed from another module");
}

TEST_CASE("methods normalize value calls and permit cross-file private access")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << R"ryo(private type Counter struct { private value i64 }
func main() {
    counter := Counter{value: 3};
    print(Counter.read(&counter));
    print(counter.read());
    print(Counter.constant());
}
)ryo";
    std::ofstream(package.path() / "methods.ryo")
        << R"ryo(private func Counter.read(self *Counter) i64 {
    return self.value;
}
func Counter.constant() i64 { return 7; }
)ryo";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "method-program",
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "method-output.txt";
    REQUIRE(std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
        == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "3\n3\n7\n");
}

TEST_CASE("imported methods resolve through their defining module")
{
    TemporaryPackage package;
    std::filesystem::create_directories(package.path() / "model");
    std::ofstream(package.path() / "main.ryo") << R"ryo(import "model";
func main() {
    box := model.Box{value: 6};
    print(model.Box.read(&box));
    print(box.read());
    pointer := &box;
    print(pointer.read());
}
)ryo";
    std::ofstream(package.path() / "model" / "box.ryo") << R"ryo(type Box struct { value i64 }
func Box.read(self *Box) i64 { return self.value; }
)ryo";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "imported-method-program",
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "imported-method-output.txt";
    REQUIRE(std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
        == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "6\n6\n6\n");
}

TEST_CASE("private methods cannot be called from an importing module")
{
    TemporaryPackage package;
    std::filesystem::create_directories(package.path() / "model");
    std::ofstream(package.path() / "main.ryo") << R"ryo(import "model";
func main() { model.Box.hidden(); }
)ryo";
    std::ofstream(package.path() / "model" / "box.ryo") << R"ryo(type Box struct {}
private func Box.hidden() {}
)ryo";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
    });
    CHECK_FALSE(result.success);
    CHECK(std::ranges::any_of(result.diagnostics, [](const auto &diagnostic) {
        return diagnostic.message == "private method cannot be called from another module";
    }));
}

TEST_CASE("methods on parameterized named types use the owner's type arguments")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Marker[T] struct {}
func Marker[T].identity(value T) T { return value; }
type Choice[T] enum { Some(T) }
func Choice[T].tag(self Choice[T]) i64 { return 3; }
func main() {
    print(Marker[i64].identity(9));
    choice := Choice.Some(8);
    print(choice.tag());
}
)ryo";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "generic-method-program",
    });
    std::string diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics += diagnostic.message + "\n";
    INFO(diagnostics);
    REQUIRE(result.success);
    const auto output = package.path() / "generic-method-output.txt";
    REQUIRE(std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
        == 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "9\n3\n");
}

TEST_CASE("module import cycles are rejected")
{
    TemporaryPackage package;
    std::filesystem::create_directories(package.path() / "alpha" / "beta");
    std::ofstream(package.path() / "main.ryo") << R"ryo(import "alpha";
func main() {}
)ryo";
    std::ofstream(package.path() / "alpha" / "alpha.ryo") << R"ryo(import "alpha/beta";
)ryo";
    std::ofstream(package.path() / "alpha" / "beta" / "beta.ryo") << R"ryo(import "alpha";
)ryo";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
    });
    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(
        result.diagnostics.front().message == "module import cycle: alpha -> alpha/beta -> alpha");
}

TEST_CASE("a source file cannot import the same module more than once")
{
    TemporaryPackage package;
    std::filesystem::create_directories(package.path() / "data");
    std::ofstream(package.path() / "main.ryo") << R"ryo(import "data" as first;
import "data" as second;
func main() {}
)ryo";
    std::ofstream(package.path() / "data" / "data.ryo") << "";

    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
    });
    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message
        == "module imported more than once in this file: `data`");
}
