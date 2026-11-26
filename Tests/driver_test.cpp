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
#include <string_view>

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

TEST_CASE("generic calls use contextual and interface inferred types")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(import "std/testing";
type Maybe[T] enum { None, Some(T) }
type Source struct {}
type ReadAs[T] interface { read() T; }
type CheckHandler struct {}
func Source.read() i32 { return 7; }
handler (CheckHandler) {
    fail() { return; }
}
func identity[T](value T) T { return value; }
func choose[T](left Maybe[T], right T) Maybe[T] { return left; }
func retain[T, C: ReadAs[T]](value C) C { return value; }
func check(condition bool) {
    testing.expect(condition) with CheckHandler{};
    testing.expect_eq(condition, true) with CheckHandler{};
}
func main() {
    var first Maybe[i32] = identity(Maybe.Some(i32(7)));
    second := choose(Maybe.Some(i32(4)), i32(5));
    check(identity(i32(7)) == i32(7));
    retain(Source{});
}
)ryo";

    const auto executable = package.path() / "inferred-program";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = executable,
    });
    if (!result.success) {
        for (const auto &diagnostic : result.diagnostics) {
            MESSAGE(diagnostic.line << ":" << diagnostic.column << " " << diagnostic.message);
        }
    }
    REQUIRE(result.success);

    const auto command = "\"" + result.output_path.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);
}

TEST_CASE("test blocks run independently and assertion failures do not stop later tests")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(import "std/testing";
test "passes" { testing.expect_eq(2 + 2, 4); }
test "fails" { testing.expect(false); print("unreachable"); }
test "continues" { testing.expect(true); }
)ryo";

    const auto executable = package.path() / "test-program";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = executable,
        .test_mode = true,
    });
    if (!result.success) {
        for (const auto &diagnostic : result.diagnostics) {
            MESSAGE(diagnostic.line << ":" << diagnostic.column << " " << diagnostic.message);
        }
    }
    REQUIRE(result.success);

    const auto output = package.path() / "test-output.txt";
    const auto command = "\"" + result.output_path.string() + "\" > \"" + output.string() + "\"";
    CHECK(std::system(command.c_str()) != 0);
    std::ifstream stream(output, std::ios::binary);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    const auto source_path = std::filesystem::canonical(package.path() / "main.ryo")
                                 .lexically_relative(std::filesystem::current_path());
    const auto path_prefix = source_path.generic_string() + ":";
    CHECK(actual.find("PASS " + path_prefix + "2 passes\n") != std::string::npos);
    CHECK(actual.find("FAIL " + path_prefix + "3 fails\n") != std::string::npos);
    CHECK(actual.find("PASS " + path_prefix + "4 continues\n") != std::string::npos);
}

TEST_CASE("failure metadata survives wrappers resumption and forwarding")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(import "std/testing";
type Recover struct {}
handler (Recover) { fail() { resume(); } }
type Forward struct {}
handler (Forward) { fail() { testing.Failure.fail(); } }
func inner() uses [testing.Failure] {
    testing.expect(false) with Recover{};
    testing.expect_eq(i64(-1), i64(2));
}
func outer() uses [testing.Failure] { inner(); }
func ordinary() uses [testing.Failure] {
    testing.expect(false);
}
test "direct" {
    testing.expect(true);
    testing.expect(false);
    print("unreachable");
}
test {
    outer();
}
test "forward" {
    testing.expect_eq(i32(1), i32(2)) with Forward{};
    print("unreachable");
}
test "recovered" {
    testing.expect_eq(i64(1), i64(2)) with Recover{};
    testing.expect(false);
}
test "ordinary" { ordinary(); }
test "continues" {
    testing.expect_eq(i64(1), i64(1));
}
)ryo";
    const auto path = std::filesystem::canonical(package.path() / "main.ryo")
                          .lexically_relative(std::filesystem::current_path()).generic_string();
    const std::string expected =
        "FAIL " + path + ":14 direct\n"
        "  at " + path + ":16:5\n"
        "FAIL " + path + ":19\n"
        "  at " + path + ":20:5\n"
        "FAIL " + path + ":22 forward\n"
        "  at " + path + ":23:5\n"
        "FAIL " + path + ":26 recovered\n"
        "  at " + path + ":28:5\n"
        "FAIL " + path + ":30 ordinary\n"
        "  at " + path + ":30:19\n"
        "PASS " + path + ":31 continues\n";
    for (const auto optimization : { ryo::compiler::OptLevel::O0, ryo::compiler::OptLevel::O3 }) {
        const auto result = ryo::compiler::Driver{}.compile({
            .project_directory = package.path(),
            .output = package.path() / "diagnostics",
            .test_mode = true,
            .opt_level = optimization,
        });
        for (const auto &diagnostic : result.diagnostics)
            INFO(diagnostic.message);
        REQUIRE(result.success);
        const auto output = package.path() / "output.txt";
        CHECK(std::system(("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str()) != 0);
        std::ifstream stream(output);
        const std::string actual(std::istreambuf_iterator<char>{stream}, {});
        CHECK(actual == expected);
    }
    for (const auto *target : { "x86_64-unknown-linux-gnu", "x86_64-pc-windows-msvc" }) {
        const auto result = ryo::compiler::Driver{}.compile({
            .project_directory = package.path(),
            .emit = ryo::compiler::EmitKind::LlvmIr,
            .test_mode = true,
            .target_triple = target,
        });
        INFO(target);
        for (const auto &diagnostic : result.diagnostics)
            INFO(diagnostic.message);
        CHECK(result.success);
    }
}

TEST_CASE("ordinary builds omit failure metadata and diagnostic formatters")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(import "std/testing";
type Recover struct {}
handler (Recover) { fail() { resume(); } }
func check() uses [testing.Failure] { testing.expect_eq(i64(-1), i64(2)); }
func main() { check() with Recover{}; }
)ryo";
    const auto result = ryo::compiler::Driver{}.compile({
        .project_directory = package.path(),
        .emit = ryo::compiler::EmitKind::LlvmIr,
        .opt_level = ryo::compiler::OptLevel::O0,
    });
    for (const auto &diagnostic : result.diagnostics)
        INFO(diagnostic.message);
    REQUIRE(result.success);
    CHECK(result.debug_output.find("effect.metadata") == std::string::npos);
    CHECK(result.debug_output.find("effect.location") == std::string::npos);
    CHECK(result.debug_output.find("ryo_print_") == std::string::npos);
}

TEST_CASE("generic obligations survive inference and are checked after substitution")
{
    TemporaryPackage package;
    const auto has_diagnostic = [](const auto &result, std::string_view text) {
        return std::ranges::any_of(result.diagnostics, [&](const auto &diagnostic) {
            return diagnostic.message.find(text) != std::string::npos;
        });
    };
    std::ofstream(package.path() / "main.ryo") << R"ryo(
func sum_left[T, E](a T, b E) T { return a + b; }
func sum_right[T, E](a T, b E) E { return a + b; }
func same[T](a T, b T) T { return a; }
func forward[A, B](a A, b B) A { return sum_left(a, b); }
func equal[E, T](a E, b T) bool { return a == b; }
func negate[T](value T) T { return -value; }
func main() {
    sum_left(i32(1), i32(2));
    sum_right(i32(1), i32(2));
    same(i32(1), i32(2));
    forward(i32(1), i32(2));
    equal(i32(1), i32(1));
    negate(i32(1));
}
)ryo";

    const auto accepted = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "accepted",
    });
    for (const auto &diagnostic : accepted.diagnostics)
        INFO(diagnostic.message);
    CHECK(accepted.success);

    std::ofstream(package.path() / "main.ryo") << R"ryo(
func sum_left[T, E](a T, b E) T { return a + b; }
func equal[E, T](a E, b T) bool { return a == b; }
func negate[T](value T) T { return -value; }
func main() {
    sum_left(i32(1), i64(2));
}
)ryo";
    const auto mismatched_arithmetic = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "mismatched-arithmetic",
    });
    CHECK_FALSE(mismatched_arithmetic.success);
    CHECK(has_diagnostic(mismatched_arithmetic, "generic type requirement is not satisfied"));

    std::ofstream(package.path() / "main.ryo") << R"ryo(
func sum_left[T, E](a T, b E) T { return a + b; }
func forward[A, B](a A, b B) A { return sum_left(a, b); }
func main() {
    forward(i32(1), i64(2));
}
)ryo";
    const auto propagated_constraint = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "propagated-constraint",
    });
    CHECK_FALSE(propagated_constraint.success);
    CHECK(has_diagnostic(propagated_constraint, "generic type requirement is not satisfied"));

    std::ofstream(package.path() / "main.ryo") << R"ryo(
func equal[E, T](a E, b T) bool { return a == b; }
func main() {
    equal(i32(1), i64(1));
}
)ryo";
    const auto mismatched_equality = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "mismatched-equality",
    });
    CHECK_FALSE(mismatched_equality.success);
    CHECK(has_diagnostic(mismatched_equality, "generic type requirement is not satisfied"));

    std::ofstream(package.path() / "main.ryo") << R"ryo(
func negate[T](value T) T { return -value; }
func main() {
    negate(true);
}
)ryo";
    const auto invalid_integer_requirement = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "invalid-integer-requirement",
    });
    CHECK_FALSE(invalid_integer_requirement.success);
    CHECK(has_diagnostic(invalid_integer_requirement,
        "generic type requirement is not satisfied"));

    std::ofstream(package.path() / "main.ryo") << R"ryo(
func same[T](a T, b T) {}
func invalid_shape[A, B](a *A, b []B) { same(a, b); }
func main() {}
)ryo";
    const auto impossible_template_relation = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "impossible-template-relation",
    });
    CHECK_FALSE(impossible_template_relation.success);
    CHECK(has_diagnostic(impossible_template_relation, "argument 2 type mismatch"));
}

TEST_CASE("ordinary builds ignore test block bodies")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << "test \"not checked in build mode\" { unknown_function(); }\nfunc main() {}\n";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "program",
    });
    if (!result.success) {
        for (const auto &diagnostic : result.diagnostics)
            MESSAGE(diagnostic.line << ":" << diagnostic.column << " " << diagnostic.message);
    }
    CHECK(result.success);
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

TEST_CASE("Self methods and interface receiver shorthand run")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(
type Copyable interface { copy(self) Self; }
type PointerCopyable interface { pointer(*self) *Self; }
type Box struct { value i32 }
type Generic[T] struct { value T }
type Flag enum { No, Yes }
func Box.make() Self { return Self{value: 42}; }
func Box.copy(value Self) Self { return value; }
func Box.pointer(value *Self) *Self { return ptr_cast[*Self](value); }
func Generic[T].make(value T) Self { return Self{value: value}; }
func Flag.copy(value Self) Self { return value; }
func require[T: Copyable](value T) T { return value; }
func require_pointer[T: PointerCopyable](value T) T { return value; }
func main() {
    box := Box.make();
    next := require(box).copy();
    print(next.value);
    pointer := box.pointer();
    print(pointer.value);
    require_pointer(box);
    generic := Generic[i32].make(i32(9));
    print(generic.value);
    print(Flag.Yes.copy());
}
)ryo";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "self-method",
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
    CHECK(actual == "42\n42\n9\nFlag.Yes\n");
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

TEST_CASE("a handler can abandon a suspended computation and return the handle result")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Failure effect { fail(code i64); }
type Recover struct {}
handler (Recover) { fail(code i64) { return 40; } }
func read() i64 uses [Failure] {
    Failure.fail(1);
    print("unreachable");
    return 7;
}
func main() {
    print((read() + 1) with Recover{});
}
)ryo";
    const auto executable = package.path() / "abandon-effect-program";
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
    CHECK(actual == "40\n");
}

TEST_CASE("a handler can abandon and return an aggregate through its final expression")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Failure effect { stop(); }
type Outcome struct { code i64, message string }
type Recover struct {}
handler (Recover) {
    stop() { Outcome{code: 9, message: "failed"}; }
}
func read() Outcome uses [Failure] {
    Failure.stop();
    return Outcome{code: 0, message: "success"};
}
func main() {
    print(read() with Recover{});
}
)ryo";
    const auto executable = package.path() / "abandon-aggregate-program";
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
    CHECK(actual == "Outcome{code: 9, message: \"failed\"}\n");
}

TEST_CASE("a handler can supply the expected result when the handled body never completes")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Failure effect { stop(); }
type Recover struct {}
handler (Recover) { stop() { return 9; } }
func fail() i64 uses [Failure] {
    Failure.stop();
    panic();
}
func main() {
    var result i64 = fail() with Recover{};
    print(result);
}
)ryo";
    const auto executable = package.path() / "abandon-never-body-program";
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
    CHECK(actual == "9\n");
}

TEST_CASE("handler result inference returns through a never-completing body")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Failure effect { stop() i64; }
type Recover struct {}
handler (Recover) { stop() { return 9; } }
func main() {
    print((Failure.stop() + panic()) with Recover{});
}
)ryo";
    const auto executable = package.path() / "inferred-abandon-result-program";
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
    CHECK(actual == "9\n");
}

TEST_CASE("a handler may resume on one branch and abandon on another")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Ask effect { value() i64; }
type Choice struct { should_resume bool }
handler (choice Choice) {
    value() {
        if choice.should_resume {
            return resume(5);
        }
        return 40;
    }
}
func read() i64 uses [Ask] { return Ask.value() + 1; }
func main() {
    print(read() with Choice{should_resume: true});
    print(read() with Choice{should_resume: false});
}
)ryo";
    const auto executable = package.path() / "mixed-resumption-program";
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
    CHECK(actual == "6\n40\n");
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
    const auto output = package.path() / "output.txt";
    REQUIRE(std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
        == 0);
    std::ifstream stream(output);
    const std::string actual(std::istreambuf_iterator<char> { stream }, { });
    CHECK(actual == "none\n");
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

TEST_CASE("generic structure construction retains field declaration identity")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Left[T] struct { value T }
type Right[T] struct { value T }
type Empty[T] struct {}
func Left[T].make(value T) Self { return Self{value: value}; }
func Right[T].make(value T) Self { return Self{value: value}; }
func Empty[T].make() Self { return Self{}; }
func main() {
    left := Left[i64].make(10);
    right := Right[i64].make(20);
    print(left.value);
    print(right.value);
    print(Left[i64].make(30).value);
    print(Empty[i64].make());
}
)ryo";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "generic-fields",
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
    CHECK(actual == "10\n20\n30\nEmpty{}\n");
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

TEST_CASE("location evaluation snapshots slices and switch scrutinees exactly once")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Choice enum { Item(i32), Empty }
func replace(items *[]i32, pointer *i32) i32 {
    *items = []i32(pointer, usize(1));
    return 9;
}
func change_index(items *[]i32, pointer *i32) usize {
    *items = []i32(pointer, usize(1));
    return 0;
}
func next(counter *i32) usize {
    *counter = *counter + 1;
    return 0;
}
func main() {
    var first i32 = 1;
    var second i32 = 2;
    items := []i32(&first, usize(1));
    items[0] = replace(&items, &second);
    print(first);
    print(second);
    items = []i32(&first, usize(1));
    print(items[change_index(&items, &second)]);
    choice := Choice.Item(7);
    choices := []Choice(&choice, usize(1));
    var counter i32 = 0;
    switch choices[next(&counter)] {
    case Choice.Item(value): print(value);
    case Choice.Empty: print(0);
    }
    print(counter);
    row := []i32(&first, usize(1));
    rows := [][]i32(&row, usize(1));
    rows[0][0] = 11;
    print(first);
}
)ryo";
    for (const auto level : { ryo::compiler::OptLevel::O0, ryo::compiler::OptLevel::O3 }) {
        const auto result = ryo::compiler::Driver { }.compile({
            .project_directory = package.path(),
            .output = package.path() / "locations",
            .opt_level = level,
        });
        for (const auto &diagnostic : result.diagnostics)
            MESSAGE(diagnostic.message);
        REQUIRE(result.success);
        const auto output = package.path() / "output.txt";
        REQUIRE(
            std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
            == 0);
        std::ifstream stream(output);
        const std::string actual(std::istreambuf_iterator<char> { stream }, { });
        CHECK(actual == "9\n2\n9\n7\n1\n11\n");
    }
}

TEST_CASE("slice bounds fail before an assignment right hand side is evaluated")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(func rhs() i32 {
    print("rhs");
    return 1;
}
func main() {
    var item i32 = 0;
    items := []i32(&item, usize(0));
    items[0] = rhs();
}
)ryo";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "bounds",
    });
    for (const auto &diagnostic : result.diagnostics)
        MESSAGE(diagnostic.message);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    CHECK(std::system(
              ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\" 2>/dev/null")
                  .c_str())
        != 0);
    CHECK(std::filesystem::file_size(output) == 0);
}

TEST_CASE("compatible external declarations share one native symbol")
{
    TemporaryPackage package;
    std::filesystem::create_directories(package.path() / "native");
    std::ofstream(package.path() / "native" / "native.ryo")
        << "extern func ryo_alloc(size usize, alignment usize) *u8;\n";
    std::ofstream(package.path() / "main.ryo") << R"ryo(import "native";
extern func ryo_alloc(size usize, alignment usize) *u8;
extern func ryo_release(pointer *u8);
func main() {
    first := ryo_alloc(8, 8);
    second := native.ryo_alloc(8, 8);
    print(first != nil && second != nil);
    ryo_release(first);
    ryo_release(second);
}
)ryo";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "externs",
    });
    for (const auto &diagnostic : result.diagnostics)
        MESSAGE(diagnostic.message);
    REQUIRE(result.success);
    REQUIRE(std::system(("\"" + result.output_path.string() + "\"").c_str()) == 0);
}

TEST_CASE("incompatible external declarations across modules report their native symbol")
{
    TemporaryPackage package;
    std::filesystem::create_directories(package.path() / "other");
    std::string other = "extern func native(value i64);\n";
    std::string source = R"ryo(import "other";
extern func native(value i32);
func main() {
    native(1);
    other.native(2);
}
)ryo";
    SUBCASE("different scalar signatures") { }
    SUBCASE("opaque pointers do not hide byval requirements")
    {
        other = R"ryo(type Large struct { x i64, y i64, z i64 }
extern func native(value Large);
)ryo";
        source = R"ryo(import "other";
extern func native(value *u8);
func main() {
    native(nil);
    other.native(other.Large{x: 1, y: 2, z: 3});
}
)ryo";
    }
    SUBCASE("byval parameters must agree on their storage layout")
    {
        other = R"ryo(type B struct { x i64, y i64, z i64, w i64 }
extern func native(value B);
)ryo";
        source = R"ryo(import "other";
type A struct { x i64, y i64, z i64 }
extern func native(value A);
func main() {
    native(A{x: 1, y: 2, z: 3});
    other.native(other.B{x: 1, y: 2, z: 3, w: 4});
}
)ryo";
    }
    SUBCASE("indirect returns must agree on their storage layout")
    {
        other = R"ryo(type B struct { x i64, y i64, z i64, w i64 }
extern func native() B;
)ryo";
        source = R"ryo(import "other";
type A struct { x i64, y i64, z i64 }
extern func native() A;
func main() { native(); other.native(); }
)ryo";
    }
    std::ofstream(package.path() / "other" / "other.ryo") << other;
    std::ofstream(package.path() / "main.ryo") << source;
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .emit = ryo::compiler::EmitKind::LlvmIr,
    });
    CHECK_FALSE(result.success);
    CHECK(std::ranges::any_of(result.diagnostics, [](const auto &diagnostic) {
        return diagnostic.message.find("incompatible declarations of external symbol `native`")
            != std::string::npos;
    }));
}

TEST_CASE("generic expansion has a deterministic limit and an instantiation chain")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Box[T] struct { value T }
func expand[T]() { expand[Box[T]](); }
func main() { expand[i32](); }
)ryo";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .emit = ryo::compiler::EmitKind::LlvmIr,
        .dump_on_error = true,
    });
    CHECK_FALSE(result.success);
    CHECK(
        result.error_dump.find("phase=instance-collection status=unverified") != std::string::npos);
    CHECK(std::ranges::any_of(result.diagnostics, [](const auto &diagnostic) {
        return diagnostic.message.find("generic instantiation depth limit") != std::string::npos
            && diagnostic.message.find("expand") != std::string::npos
            && diagnostic.message.find(" -> ") != std::string::npos;
    }));
}

TEST_CASE("stored booleans and unit fields preserve their specified layout")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Empty struct { value () }
type Flags struct { first bool, empty (), second bool }
type Large struct { flag bool, value u64, empty (), next bool }
type Choice enum { First(bool), Second(bool), Unit(()) }
func copy(value Flags) Flags { return value; }
func copy_large(value Large) Large { return value; }
func show(value Choice) { print(value); }
func main() {
    print(sizeof(bool));
    print(alignof(bool));
    print(sizeof(Empty));
    print(sizeof(Flags));
    flags := copy(Flags{first: true, empty: (), second: false});
    pointer := &flags.first;
    *pointer = false;
    items := []bool(&flags.second, usize(1));
    items[0] = true;
    print(copy(flags));
    print(copy_large(Large{next: false, empty: (), value: 42, flag: true}));
    show(Choice.First(true));
    show(Choice.Second(false));
    show(Choice.Unit(()));
    empty := []Empty(nil, usize(1));
    empty[0] = Empty{value: ()};
    print(empty[0]);
    object := &Empty{value: ()};
    print(object != nil);
    print(*object);
}
)ryo";
    for (const auto level : { ryo::compiler::OptLevel::O0, ryo::compiler::OptLevel::O3 }) {
        const auto result = ryo::compiler::Driver { }.compile({
            .project_directory = package.path(),
            .output = package.path() / "layout",
            .opt_level = level,
        });
        for (const auto &diagnostic : result.diagnostics)
            MESSAGE(diagnostic.message);
        REQUIRE(result.success);
        const auto output = package.path() / "output.txt";
        REQUIRE(
            std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
            == 0);
        std::ifstream stream(output);
        const std::string actual(std::istreambuf_iterator<char> { stream }, { });
        CHECK(actual
            == "1\n1\n0\n2\nFlags{first: false, empty: (), second: true}\n"
               "Large{flag: true, value: 42, empty: (), next: false}\n"
               "Choice.First(true)\nChoice.Second(false)\nChoice.Unit(())\nEmpty{value: ()}\n"
               "true\nEmpty{value: ()}\n");
    }
    for (const auto *target :
        { "aarch64-apple-macosx", "x86_64-apple-macosx", "aarch64-unknown-linux-gnu",
            "x86_64-unknown-linux-gnu", "aarch64-pc-windows-msvc", "x86_64-pc-windows-msvc" }) {
        const auto result = ryo::compiler::Driver { }.compile({
            .project_directory = package.path(),
            .emit = ryo::compiler::EmitKind::LlvmIr,
            .opt_level = ryo::compiler::OptLevel::O0,
            .target_triple = target,
        });
        INFO(target);
        for (const auto &diagnostic : result.diagnostics)
            MESSAGE(diagnostic.message);
        CHECK(result.success);
    }
}

TEST_CASE("recursive structures have finite layouts through slice descriptors")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << R"ryo(type Node struct { value i64, children []Node }
func copy(node Node) Node { return node; }
func main() {
    leaf := Node{value: 7, children: []Node(nil, usize(0))};
    root := copy(Node{value: 1, children: []Node(&leaf, usize(1))});
    (root.children[0]).value = 9;
    print(leaf.value);
    print((root.children[0]).children.len);
    print(root.value);
}
)ryo";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "recursive-slice",
    });
    for (const auto &diagnostic : result.diagnostics)
        MESSAGE(diagnostic.message);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    REQUIRE(std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
        == 0);
    std::ifstream stream(output);
    const std::string actual(std::istreambuf_iterator<char> { stream }, { });
    CHECK(actual == "9\n0\n1\n");
}

TEST_CASE("loop condition temporaries retain distinct live objects")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Cell struct { value i64 }
func remember(first **Cell, current *Cell) bool {
    if *first == nil { *first = current; }
    print((*first).value);
    print(current.value);
    return current.value < 3;
}
func main() {
    var first *Cell = nil;
    var i i64 = 0;
    while remember(&first, &Cell{value: i}) {
        i = i + 1;
        if i == 1 { continue; }
    }
    print(first.value);
    var second *Cell = nil;
    while remember(&second, &Cell{value: i}) { break; }
    print(first != second);
}
)ryo";
    for (const auto level : { ryo::compiler::OptLevel::O0, ryo::compiler::OptLevel::O3 }) {
        const auto result = ryo::compiler::Driver { }.compile({
            .project_directory = package.path(),
            .output = package.path() / "lifetimes",
            .opt_level = level,
        });
        for (const auto &diagnostic : result.diagnostics)
            MESSAGE(diagnostic.message);
        REQUIRE(result.success);
        const auto output = package.path() / "output.txt";
        REQUIRE(
            std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
            == 0);
        std::ifstream stream(output);
        const std::string actual(std::istreambuf_iterator<char> { stream }, { });
        CHECK(actual == "0\n0\n0\n1\n0\n2\n0\n3\n0\n3\n3\ntrue\n");
    }
}

TEST_CASE("structure field placement preserves source evaluation order")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Pair struct { first i64, second i64 }
func next(counter *i64) i64 { *counter = *counter + 1; return *counter; }
func main() {
    var counter i64 = 0;
    pair := Pair{second: next(&counter), first: next(&counter)};
    print(pair);
}
)ryo";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "field-order",
    });
    for (const auto &diagnostic : result.diagnostics)
        MESSAGE(diagnostic.message);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    REQUIRE(std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
        == 0);
    std::ifstream stream(output);
    const std::string actual(std::istreambuf_iterator<char> { stream }, { });
    CHECK(actual == "Pair{first: 2, second: 1}\n");
}

TEST_CASE("unsigned narrow slice indices retain their positive value")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo")
        << R"ryo(extern func ryo_alloc(size usize, alignment usize) *u8;
extern func ryo_release(pointer *u8);
func main() {
    pointer := ryo_alloc(256, 1);
    items := []u8(pointer, usize(256));
    items[u8(200)] = 42;
    print(items[usize(200)]);
    ryo_release(pointer);
}
)ryo";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "index-width",
    });
    for (const auto &diagnostic : result.diagnostics)
        MESSAGE(diagnostic.message);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    REQUIRE(std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
        == 0);
    std::ifstream stream(output);
    const std::string actual(std::istreambuf_iterator<char> { stream }, { });
    CHECK(actual == "42\n");
}

TEST_CASE("never-valued operands stop later operand evaluation")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(func rhs() i64 { print("rhs"); return 1; }
func main() { print(panic() + rhs()); }
)ryo";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "never",
    });
    for (const auto &diagnostic : result.diagnostics)
        MESSAGE(diagnostic.message);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    CHECK(std::system(
              ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\" 2>/dev/null")
                  .c_str())
        != 0);
    CHECK(std::filesystem::file_size(output) == 0);
}

TEST_CASE("temporary addresses survive synchronous continuation resumption")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"ryo(type Cell struct { value i64 }
type Tick effect { step(); }
type Clock struct {}
handler (Clock) { step() { return resume(); } }
func remember(first **Cell, current *Cell) bool {
    if *first == nil { *first = current; }
    print((*first).value);
    return current.value < 3;
}
func exercise() uses [Tick] {
    var first *Cell = nil;
    var i i64 = 0;
    while remember(&first, &Cell{value: i}) {
        Tick.step();
        i = i + 1;
    }
    print(first.value);
}
func main() { exercise() with Clock{}; }
)ryo";
    for (const auto level : { ryo::compiler::OptLevel::O0, ryo::compiler::OptLevel::O3 }) {
        const auto result = ryo::compiler::Driver { }.compile({
            .project_directory = package.path(),
            .output = package.path() / "temporary-continuation",
            .opt_level = level,
        });
        for (const auto &diagnostic : result.diagnostics)
            MESSAGE(diagnostic.message);
        REQUIRE(result.success);
        const auto output = package.path() / "output.txt";
        REQUIRE(
            std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
            == 0);
        std::ifstream stream(output);
        const std::string actual(std::istreambuf_iterator<char> { stream }, { });
        CHECK(actual == "0\n0\n0\n0\n0\n");
    }
}
