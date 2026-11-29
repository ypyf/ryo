#include <ryo/compiler/driver.hpp>
#include <ryo/compiler/lexer.hpp>
#include <ryo/compiler/parser.hpp>
#include <ryo/compiler/type_checker.hpp>
#include <ryo/compiler/type_solver.hpp>

#include <doctest/doctest.h>

#include <ryo/compiler/big_int.hpp>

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

std::optional<std::vector<ryo::compiler::TypeDiagnostic>> effect_diagnostics(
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
    return ryo::compiler::TypeChecker { files }.check().diagnostics;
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

TEST_CASE("integer constants use context and default to i32")
{
    const auto diagnostics = effect_diagnostics(R"(
func main() {
    var a u8 = 0xff;
    var b = 10;
    var c = 0b1010 + 0x5;
    var d i16 = 10 + 20;
    take_u8(a);
    take_i32(b);
    take_i32(c);
    take_i16(d);
}

func take_u8(value u8) {}
func take_i32(value i32) {}
func take_i16(value i16) {}
)");
    REQUIRE(diagnostics.has_value());
    CHECK(diagnostics->empty());
}

TEST_CASE("compile-time integers preserve arbitrary precision and conversion bits")
{
    const auto value = ryo::compiler::BigInt::parse("0x10000000000000000");
    REQUIRE(value.has_value());
    CHECK(value->decimal() == "18446744073709551616");
    CHECK_FALSE(value->fits_unsigned(64));
    CHECK(value->truncate(64).is_zero());
}

TEST_CASE("integer constants require representability in direct context")
{
    const auto diagnostics = effect_diagnostics(R"(
func main() { var value u8 = 256; }
)");
    REQUIRE(diagnostics.has_value());
    CHECK(std::ranges::any_of(*diagnostics, [](const auto &diagnostic) {
        return diagnostic.message == "integer constant is out of range for `u8`";
    }));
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

TEST_CASE("unused function type parameters have a named declaration diagnostic")
{
    constexpr std::string_view source = R"(
func foo[T, E, D](a T, b E) E {
    return a + b;
}
func main() {
    a := i32(1);
    b := i32(2);
    foo(a, b);
}
)";
    const auto diagnostics = effect_diagnostics(source);
    REQUIRE(diagnostics.has_value());
    REQUIRE(diagnostics->size() == 1);
    CHECK(diagnostics->front().message == "unused type parameter 'D'");
    CHECK(diagnostics->front().span.begin_offset == source.find("D]"));
    CHECK(diagnostics->front().span.end_offset == diagnostics->front().span.begin_offset + 1);
}

TEST_CASE("generic parameters do not inherit members from same-named declarations")
{
    for (const auto *access : { "value.x", "value.read()" }) {
        const auto source = std::string(R"(
type T struct { x i64 }
func T.read(value T) i64 { return value.x; }
func unconstrained[T](value T) i64 { return )")
            + access + R"(; }
func main() {}
)";
        const auto diagnostics = effect_diagnostics(source);
        REQUIRE(diagnostics.has_value());
        CHECK_FALSE(diagnostics->empty());
    }
}

TEST_CASE("generic identities survive aliases pointers and separate parameter scopes")
{
    TemporaryPackage package;
    std::ofstream(package.path() / "main.ryo") << R"(
type T struct { unrelated bool }
type Box[T] struct { value T }
type Wrapped[T] = Box[T];
func Box[T].read(value *Self) T { return value.value; }
func Box[T].make(value T) Self { return Self{value: value}; }
func identity[T](value T) T { return value; }
func indirect[T](value *T) T { return identity(*value); }
func shadow[i64](value i64) i64 { return value; }
func main() {
    var box Wrapped[i64] = Box[i64].make(41);
    copied := indirect(&box);
    number := copied.read();
    print(identity(number) + 1);
    print(shadow(true));
}
)";
    const auto result = ryo::compiler::Driver { }.compile({
        .project_directory = package.path(),
        .output = package.path() / "generic-identities",
    });
    std::string messages;
    for (const auto &diagnostic : result.diagnostics)
        messages += diagnostic.message + "\n";
    INFO(messages);
    REQUIRE(result.success);
    const auto output = package.path() / "output.txt";
    REQUIRE(std::system(
                ("\"" + result.output_path.string() + "\" > \"" + output.string() + "\"").c_str())
        == 0);
    std::ifstream stream(output);
    const std::string actual(
        std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> { });
    CHECK(actual == "42\ntrue\n");
}

TEST_CASE("import bindings belong to each checking context and HIR outlives source syntax")
{
    ryo::compiler::HIRProgram hir;
    {
        std::vector<ryo::compiler::SourceFile> files;
        for (const auto *source : { "import \"selected\"; func read(value selected.Item) i64 { "
                                    "return value.x; } func main() {}",
                 "type Item struct { x i64 }", "type Item struct { y bool }" }) {
            auto parsed = ryo::compiler::parse(ryo::compiler::Lexer { }.lex(source).tokens);
            REQUIRE(parsed.source.has_value());
            files.push_back(std::move(*parsed.source));
        }
        files[1].module_path = "first";
        files[1].is_entry_module = false;
        files[2].module_path = "second";
        files[2].is_entry_module = false;
        const auto *import = &files[0].imports.front();
        auto first = ryo::compiler::TypeChecker { files, { { import, "first" } } }.check();
        REQUIRE(first.diagnostics.empty());
        const auto second = ryo::compiler::TypeChecker { files, { { import, "second" } } }.check();
        CHECK_FALSE(second.diagnostics.empty());
        auto repeated = ryo::compiler::TypeChecker { files, { { import, "first" } } }.check();
        REQUIRE(repeated.diagnostics.empty());
        hir = std::move(repeated.hir_program);
    }
    const auto verified = ryo::compiler::verify_hir(hir);
    REQUIRE(verified.valid());
    auto mir = ryo::compiler::MirBuilder { }.lower(*verified.verified);
    ryo::compiler::analyze_mir_continuations(mir);
    CHECK(ryo::compiler::MirVerifier { }.verify(mir).valid());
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

TEST_CASE("effect contracts and lexical handler selection reach MIR")
{
    const auto lexed = ryo::compiler::Lexer { }.lex(R"(
type Ask effect { value() i64; }
type Answer struct { number i64 }
handler (h Answer) { value() { return h.number ;} }
func read() i64 uses [Ask] { return Ask.value() ;}
func main() {
    { Ask.value(); panic(); } with { Answer{number: 42} };
}
)");
    REQUIRE(lexed.diagnostics.empty());
    auto parsed = ryo::compiler::parse(lexed.tokens);
    REQUIRE(parsed.source.has_value());
    std::vector<ryo::compiler::SourceFile> files;
    files.push_back(std::move(*parsed.source));
    const auto analyzed = ryo::compiler::TypeChecker { files }.check();
    std::string type_diagnostics;
    for (const auto &diagnostic : analyzed.diagnostics)
        type_diagnostics += diagnostic.message + "\n";
    INFO(type_diagnostics);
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
    CHECK(mir.types.records[read->effect_bounds.front()].name == "Ask");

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
    CHECK(mir.types.records[binding.effect_type].name == "Ask");
    CHECK(binding.entry == 0);
    REQUIRE(binding.operations.size() == 1);
    CHECK(binding.operations.front().name == "value");
    const auto handler = std::ranges::find_if(mir.functions,
        [&](const auto &function) { return function.id == binding.operations.front().function; });
    REQUIRE(handler != mir.functions.end());
    CHECK(handler->name == "value");

    CHECK(read->continuation_points.size() == 1);
    CHECK(read->continuation_points.front().effects.size() == 1);
    CHECK(mir.types.records[read->continuation_points.front().effects.front()].name == "Ask");
    REQUIRE(ryo::compiler::verify_mir_analysis(mir, true, true).valid());
    SUBCASE("missing continuation points are rejected")
    {
        read->continuation_points.clear();
        CHECK_FALSE(ryo::compiler::verify_mir_analysis(mir, true, true).valid());
    }
    SUBCASE("suspension flags cannot hide effect operations")
    {
        read->has_continuation = false;
        read->continuation_points.clear();
        CHECK_FALSE(ryo::compiler::verify_mir_analysis(mir, true, true).valid());
    }
    SUBCASE("continuation effects must match the suspended operation")
    {
        read->continuation_points.front().effects.clear();
        CHECK_FALSE(ryo::compiler::verify_mir_analysis(mir, true, true).valid());
    }
    SUBCASE("suspension results do not exist in the captured input frame")
    {
        auto &point = read->continuation_points.front();
        const ryo::compiler::MirInstruction *suspension = nullptr;
        for (const auto &block : read->blocks)
            for (const auto &instruction : block.instructions)
                if (instruction.id == point.instruction)
                    suspension = &instruction;
        REQUIRE(suspension != nullptr);
        REQUIRE(suspension->result.has_value());
        point.live_values.push_back(*suspension->result);
        point.frame_types.push_back(suspension->type);
        CHECK_FALSE(ryo::compiler::verify_mir_analysis(mir, true, true).valid());
    }
    SUBCASE("effect completion entries must belong to a matching Handle scope")
    {
        auto &mutable_main = *std::ranges::find_if(
            mir.functions, [](const auto &function) { return function.name == "main"; });
        auto entry = std::ranges::find_if(
            mutable_main.blocks, [](const auto &block) { return block.effect_completion_entry; });
        REQUIRE(entry != mutable_main.blocks.end());
        entry->instructions.front().handler_scope = 999;
        CHECK_FALSE(ryo::compiler::MirVerifier { }.verify(mir).valid());
    }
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

    const auto before_termination = effect_diagnostics(R"(
type Ask effect { value() i64; }
type Answer struct {}
handler (Answer) {
    value() {
        resume(1);
        resume(2);
        panic();
    }
}
func read() i64 uses [Ask] { return Ask.value() ;}
func main() { print(read() with Answer{}); }
)");
    REQUIRE(before_termination.has_value());
    CHECK(std::ranges::any_of(*before_termination, [](const auto &diagnostic) {
        return diagnostic.message == "handler may resume a continuation more than once";
    }));
}

TEST_CASE("a normally completing handler may abandon its continuation")
{
    const auto abandoning = effect_diagnostics(R"(
type Ask effect { value() i64; }
type Answer struct {}
handler (Answer) { value() { return 41 ;} }
func read() i64 uses [Ask] { return Ask.value() ;}
func main() { print(read() with { Answer{} }); }
)");
    REQUIRE(abandoning.has_value());
    CHECK(abandoning->empty());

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

TEST_CASE("handler results infer a handle type when its body never completes")
{
    const auto inferred = effect_diagnostics(R"(
type Stop effect { stop(); }
type Recover struct {}
handler (Recover) { stop() { return 9; } }
func main() { print({ Stop.stop(); panic(); } with Recover{}); }
)");
    REQUIRE(inferred.has_value());
    CHECK(inferred->empty());

    const auto underdetermined = effect_diagnostics(R"(
type Stop effect { stop(); }
type Recover struct {}
handler (Recover) { stop() { return resume(); } }
func main() { print({ Stop.stop(); panic(); } with Recover{}); }
)");
    REQUIRE(underdetermined.has_value());
    CHECK(std::ranges::any_of(*underdetermined, [](const auto &diagnostic) {
        return diagnostic.message == "cannot infer with result type from handler results";
    }));

    const auto conflicting = effect_diagnostics(R"(
type Left effect { left(); }
type Right effect { right(); }
type Recovery struct {}
handler (Recovery) {
    left() { return 9; }
    right() { return true; }
}
func main() {
    print({ Left.left(); Right.right(); panic(); } with Recovery{});
}
)");
    REQUIRE(conflicting.has_value());
    CHECK(std::ranges::any_of(*conflicting, [](const auto &diagnostic) {
        return diagnostic.message == "handler results do not determine one with result type";
    }));

    const auto divergent = effect_diagnostics(R"(
type Stop effect { stop(); }
type Recover struct {}
handler (Recover) { stop() { panic(); } }
func main() { { Stop.stop(); panic(); } with Recover{}; }
)");
    REQUIRE(divergent.has_value());
    CHECK(divergent->empty());

    const auto nonlocal_return = effect_diagnostics(R"(
type Stop effect { value() i64; }
type Recover struct {}
handler (Recover) { value() { return 9; } }
func main() { print({ Stop.value(); return; } with Recover{}); }
)");
    REQUIRE(nonlocal_return.has_value());
    CHECK(nonlocal_return->empty());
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

TEST_CASE("Self outside an interface signature or method is invalid")
{
    const auto diagnostics = effect_diagnostics(R"(
type Box struct {}
func invalid(value Self) Self { return value; }
func main() {}
)");
    REQUIRE(diagnostics.has_value());
    CHECK(std::ranges::any_of(*diagnostics,
        [](const auto &diagnostic) { return diagnostic.message == "unknown type `Self`"; }));
}

TEST_CASE("interface self keeps value and pointer signatures distinct")
{
    const auto diagnostics = effect_diagnostics(R"(
type Value interface { access(self) i32; }
type Pointer interface { access(*self) i32; }
type Box struct {}
func Box.access(value *Self) i32 { return 1; }
func need_value[T: Value](value T) {}
func need_pointer[T: Pointer](value T) {}
func main() {
    box := Box{};
    need_value(box);
    need_pointer(box);
}
)");
    REQUIRE(diagnostics.has_value());
    CHECK(std::ranges::any_of(*diagnostics, [](const auto &diagnostic) {
        return diagnostic.message.find("does not satisfy") != std::string::npos;
    }));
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

TEST_CASE("operand types flow through nested expressions")
{
    const auto diagnostics = effect_diagnostics(R"(
type Maybe[T] enum { None, Some(T) }
type Box struct { value i32 }
type Source struct {}
func Source.read(self Source) i32 { return 7; }
func unknown[T]() T { return panic(); }
func identity[T](value T) T { return value; }
func main() {
    if unknown() == Maybe[i32].None { return; }
    if Maybe[i32].None == unknown() { return; }
    box := Box{value: 7};
    if unknown() == box.value { return; }
    source := Source{};
    if unknown() == source.read() { return; }
    var number i32 = -unknown();
    var pointer *i32 = identity(nil);
}
)");
    REQUIRE(diagnostics.has_value());
    for (const auto &diagnostic : *diagnostics)
        INFO(diagnostic.message);
    CHECK(diagnostics->empty());
}

TEST_CASE("generic calls combine result and argument type context")
{
    const auto diagnostics = effect_diagnostics(R"(
type Maybe[T] enum { None, Some(T) }
func identity[T](value T) T { return value; }
func choose[T](left Maybe[T], right T) Maybe[T] { return left; }
func absent[T]() Maybe[T] { return Maybe.None; }
func main() {
    var first Maybe[i32] = identity(Maybe.None);
    var second Maybe[i32] = absent();
    third := choose(Maybe.None, i32(7));
    print(first);
    print(second);
    print(third);
}
)");
    REQUIRE(diagnostics.has_value());
    CHECK(diagnostics->empty());
}

TEST_CASE("interface signatures infer only determined generic arguments")
{
    const auto inferred = effect_diagnostics(R"(
type ReadAs[T] interface { read() T; }
type Source struct {}
func Source.read() i32 { return 7; }
func retain[T, C: ReadAs[T]](value C) C { return value; }
func relay[O, S: ReadAs[O]](value S) S { return retain(value); }
func main() { print(relay(Source{})); }
)");
    REQUIRE(inferred.has_value());
    CHECK(inferred->empty());

    const auto undetermined = effect_diagnostics(R"(
type Marker[T] interface {}
type Source struct {}
func retain[T, C: Marker[T]](value C) C { return value; }
func main() { print(retain(Source{})); }
)");
    REQUIRE(undetermined.has_value());
    CHECK(std::ranges::any_of(*undetermined, [](const auto &diagnostic) {
        return diagnostic.message.find("cannot infer function type arguments") != std::string::npos;
    }));
}

TEST_CASE("interface constraints propagate through multiple generic parameters")
{
    const auto diagnostics = effect_diagnostics(R"(
type ReadAs[T] interface { read() T; }
type Source struct {}
type Holder struct {}
func Source.read() i32 { return 7; }
func Holder.read() Source { return Source{}; }
func chain[O, C: ReadAs[O], S: ReadAs[C]](value S) O { return panic(); }
func choose[O, C: ReadAs[O]](value O, source C) O { return value; }
func main() {
    value := chain(Holder{});
    var number i32 = value;
    inferred := choose(1, Source{});
    var another i32 = inferred;
}
)");
    REQUIRE(diagnostics.has_value());
    CHECK(diagnostics->empty());
}

TEST_CASE("constant parameters cannot occupy type positions")
{
    constexpr std::string_view source = R"(
func foo[T: isize]() T { return panic(); }
func main() {}
)";
    const auto diagnostics = effect_diagnostics(source);
    REQUIRE(diagnostics.has_value());
    REQUIRE(diagnostics->size() == 1);
    CHECK(diagnostics->front().message == "constant argument cannot be used as a type");
    CHECK(diagnostics->front().span.begin_offset == source.find(") T") + 2);
}

TEST_CASE("generic constraints use canonical types and reject conflicts")
{
    const auto canonical = effect_diagnostics(R"(
type Number = i32;
func same[T](left T, right T) T { return left; }
func main() { var value i32 = same(Number(1), i32(2)); }
)");
    REQUIRE(canonical.has_value());
    CHECK(canonical->empty());

    const auto conflict = effect_diagnostics(R"(
func same[T](left T, right T) T { return left; }
func main() { same(i32(1), true); }
)");
    REQUIRE(conflict.has_value());
    CHECK(std::ranges::any_of(*conflict, [](const auto &diagnostic) {
        return diagnostic.message == "argument 2 type mismatch: expected `i32`, got `bool`";
    }));
}

TEST_CASE("type solver defers defaults until all equations are available")
{
    using namespace ryo::compiler;
    HIRTypeTable types;
    const auto a = types.intern(HIRType { .name = "a" });
    const auto b = types.intern(HIRType { .name = "b" });
    types.records[a].layout = TypeLayoutFacts { };
    types.records[a].layout->scalar_signed = true;
    types.records[a].layout->scalar_bits = 32;
    TypeSolver solver(types);
    solver.origins
        = { { { .begin_offset = 1 } }, { { .begin_offset = 2 } }, { { .begin_offset = 3 } } };
    const auto value = solver.variable();
    solver.require_integer(value, 0);
    const auto preliminary = solver.solve_constraints(solver.unify(), a, false);
    CHECK(preliminary.resolve(value) == value);
    solver.equate(value, a, 1);
    const auto resolved = solver.solve_constraints(solver.unify(), a);
    CHECK(resolved.errors.empty());
    CHECK(resolved.resolve(value) == a);
    solver.equate(value, b, 2);
    const auto conflicting = solver.solve_constraints(solver.unify(), a);
    REQUIRE_FALSE(conflicting.errors.empty());
    CHECK(conflicting.errors.front().origins.front().begin_offset == 3);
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
        return diagnostic.message.starts_with("operands have no common type:")
            || diagnostic.message == "arithmetic operands require a common integer type";
    }));

    const auto slice_equality = effect_diagnostics(R"(
func equal(left []i32, right []i32) bool { return left == right ;}
func main() {}
)");
    REQUIRE(slice_equality.has_value());
    CHECK(std::ranges::any_of(*slice_equality, [](const auto &diagnostic) {
        return diagnostic.message == "equality requires an equality-comparable type";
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
        == "argument 1 type mismatch: expected `i64`, got `i32`");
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

TEST_CASE("MIR verification rejects malformed storage before LLVM lowering")
{
    using namespace ryo::compiler;
    MirProgram program;
    program.types.records.push_back({ .kind = HIRType::Kind::Unit, .id = 0 });
    program.types.records.push_back({ .kind = HIRType::Kind::Named,
        .name = "i32",
        .id = 1,
        .layout = TypeLayoutFacts { .scalar_bits = 32, .scalar_signed = true } });
    program.types.records.push_back({ .kind = HIRType::Kind::Pointer,
        .arguments = { GenericArgument { TypeId { 1 } } },
        .id = 2 });
    program.types.records.push_back({ .kind = HIRType::Kind::Named,
        .name = "bool",
        .id = 3,
        .layout
        = TypeLayoutFacts { .scalar_bits = 1, .scalar_signed = false, .scalar_boolean = true } });
    MirFunction function;
    function.return_type = 1;
    function.scopes = { { 0, std::nullopt }, { 1, 0 }, { 2, 0 } };
    function.slots = { { .id = 0, .root_kind = LocationRootKind::Local, .type = 1 } };
    MirBlock block;
    block.instructions = {
        { .id = 0, .opcode = MirOpcode::Constant, .result = 0, .type = 1, .text = "7" },
        { .id = 1,
            .opcode = MirOpcode::Initialize,
            .destination = 0,
            .type = 1,
            .operands = { 0 } },
        { .id = 2, .opcode = MirOpcode::Read, .result = 1, .type = 1, .slots = { 0 } },
    };
    block.terminator = MirTerminator { .kind = MirTerminatorKind::Return, .operands = { 1 } };
    function.blocks.push_back(block);
    program.functions.push_back(function);
    REQUIRE(MirVerifier { }.verify(program).valid());

    std::string expected;
    SUBCASE("invalid type IDs are diagnosed without indexing the type table")
    {
        program.functions[0].slots[0].type = 1000;
        expected = "slot identifier or type";
    }
    SUBCASE("type constructor children must reference the same type table")
    {
        program.types.records[2].arguments = { GenericArgument { TypeId { 1000 } } };
        expected = "invalid type reference";
        HIRProgram hir;
        hir.types = program.types;
        CHECK_FALSE(verify_hir(hir).valid());
    }
    SUBCASE("type constructor arguments must be finite")
    {
        program.types.records[2].arguments = { GenericArgument { TypeId { 2 } } };
        expected = "type constructor arguments form a cycle";
    }
    SUBCASE("structural types cannot also identify generic parameters")
    {
        program.types.records[2].parameter = 1;
        expected = "incompatible semantic identities";
    }
    SUBCASE("extern parameter slots are validated")
    {
        program.functions[0].external_symbol = "native";
        program.functions[0].parameter_slots = { 1000 };
        expected = "parameter slot";
    }
    SUBCASE("indirect addresses have compatible pointee types")
    {
        program.functions[0].slots.push_back({ .id = 1,
            .root_kind = LocationRootKind::Indirect,
            .root_declaration = 1,
            .type = 1,
            .pointer_value = 0 });
        program.functions[0].blocks[0].instructions[2].slots = { 1 };
        expected = "incompatible pointee";
    }
    SUBCASE("member projections must belong to their root type")
    {
        program.functions[0].slots.push_back({ .id = 1,
            .root_kind = LocationRootKind::Local,
            .type = 1,
            .projections = { { LocationProjection::Kind::Field, 1000, std::nullopt } } });
        expected = "slot projection";
    }
    SUBCASE("sibling scopes do not share storage")
    {
        program.functions[0].slots[0].scope = 1;
        program.functions[0].blocks[0].instructions[1].scope = 1;
        program.functions[0].blocks[0].instructions[2].scope = 2;
        expected = "outside its lexical scope";
    }
    SUBCASE("storage roots have unique identities")
    {
        program.functions[0].slots.push_back(
            { .id = 1, .root_kind = LocationRootKind::Local, .type = 1 });
        expected = "storage root identity is duplicated";
    }
    SUBCASE("only explicit writes initialize storage")
    {
        auto &instructions = program.functions[0].blocks[0].instructions;
        instructions.erase(instructions.begin() + 1);
        instructions[0].destination = 0;
        expected = "storage writes require an explicit";
    }
    SUBCASE("fresh temporaries need initialization before taking their address")
    {
        auto &owner = program.functions[0];
        owner.slots[0].root_kind = LocationRootKind::Temporary;
        owner.slots[0].fresh_on_initialize = true;
        owner.return_type = 2;
        auto &instructions = owner.blocks[0].instructions;
        instructions.erase(instructions.begin() + 1);
        instructions[1].opcode = MirOpcode::AddressOf;
        instructions[1].type = 2;
        expected = "before definite initialization";
    }
    SUBCASE("terminal control flow cannot carry normal successors")
    {
        program.functions[0].blocks[0].terminator->successors.push_back({ .id = 0, .target = 0 });
        expected = "terminal MIR operation cannot have successors";
    }
    SUBCASE("structure construction cannot produce a scalar")
    {
        program.functions[0].blocks[0].instructions[0].opcode = MirOpcode::ConstructStruct;
        expected = "structure construction requires a structure type";
    }
    SUBCASE("underlying representations cannot form cycles")
    {
        program.types.records[1].underlying = 1;
        expected = "recursive by-value storage layout";
    }
    SUBCASE("structure fields cannot form by-value cycles")
    {
        program.types.records[1].fields.push_back({ .declaration = 1, .name = "self", .type = 1 });
        expected = "recursive by-value storage layout";
    }
    SUBCASE("enum payloads cannot form by-value cycles")
    {
        program.types.records[1].variants.push_back(
            { .declaration = 1, .name = "Self", .payload = 1 });
        expected = "recursive by-value storage layout";
    }
    SUBCASE("interface methods cannot contain invalid type references")
    {
        program.types.records[1].interface_methods.push_back(
            { .name = "method", .parameter_types = { 1000 }, .variadic = { false } });
        expected = "method has an unknown parameter type";
    }
    REQUIRE_FALSE(expected.empty());
    const auto checked = MirVerifier { }.verify(program);
    CHECK_FALSE(checked.valid());
    CHECK(std::ranges::any_of(checked.diagnostics, [&](const MirDiagnostic &diagnostic) {
        return diagnostic.message.find(expected) != std::string::npos;
    }));
}

TEST_CASE("MIR slice construction verifies descriptor operand types")
{
    using namespace ryo::compiler;
    MirProgram program;
    program.types.records = {
        { .kind = HIRType::Kind::Named,
            .name = "i32",
            .id = 0,
            .layout = TypeLayoutFacts { .scalar_bits = 32, .scalar_signed = true } },
        { .kind = HIRType::Kind::Pointer,
            .arguments = { GenericArgument { TypeId { 0 } } },
            .id = 1 },
        { .kind = HIRType::Kind::Named,
            .name = "usize",
            .id = 2,
            .layout = TypeLayoutFacts { .scalar_signed = false, .pointer_sized = true } },
        { .kind = HIRType::Kind::Slice,
            .arguments = { GenericArgument { TypeId { 0 } } },
            .id = 3 },
    };
    MirFunction function;
    function.return_type = 3;
    function.scopes = { { 0, std::nullopt } };
    function.slots = {
        { .id = 0, .root_kind = LocationRootKind::Parameter, .root_declaration = 1, .type = 1 },
        { .id = 1, .root_kind = LocationRootKind::Parameter, .root_declaration = 2, .type = 2 },
    };
    function.parameter_slots = { 0, 1 };
    MirBlock block;
    block.instructions = {
        { .id = 0, .opcode = MirOpcode::Read, .result = 0, .type = 1, .slots = { 0 } },
        { .id = 1, .opcode = MirOpcode::Read, .result = 1, .type = 2, .slots = { 1 } },
        { .id = 2,
            .opcode = MirOpcode::SliceConstruct,
            .result = 2,
            .type = 3,
            .operands = { 0, 1 } },
    };
    block.terminator = MirTerminator { .kind = MirTerminatorKind::Return, .operands = { 2 } };
    function.blocks.push_back(block);
    program.functions.push_back(function);
    REQUIRE(MirVerifier { }.verify(program).valid());

    auto &construction = program.functions[0].blocks[0].instructions[2];
    std::string expected;
    SUBCASE("the result must be a slice")
    {
        construction.type = 1;
        expected = "requires a slice result type";
    }
    SUBCASE("the data operand must be a pointer")
    {
        construction.operands[0] = 1;
        expected = "requires a pointer to its element type";
    }
    SUBCASE("the pointer must address the slice element type")
    {
        program.types.records[1].arguments = { GenericArgument { TypeId { 2 } } };
        expected = "requires a pointer to its element type";
    }
    SUBCASE("pointer-sized signed lengths are not usize")
    {
        program.types.records[2].layout->scalar_signed = true;
        expected = "length must have type `usize`";
    }
    SUBCASE("fixed-width unsigned lengths are not usize")
    {
        program.types.records[2].layout->pointer_sized = false;
        program.types.records[2].layout->scalar_bits = 64;
        expected = "length must have type `usize`";
    }
    SUBCASE("a pointer cannot be used as a length")
    {
        construction.operands[1] = 0;
        expected = "length must have type `usize`";
    }
    SUBCASE("undefined operands are diagnosed")
    {
        construction.operands[0] = 1000;
        expected = "undefined value";
    }
    SUBCASE("both descriptor operands are required")
    {
        construction.operands.pop_back();
        expected = "invalid operand count";
    }
    SUBCASE("element and length aliases preserve their types")
    {
        program.types.records.push_back({ .kind = HIRType::Kind::Named,
            .name = "Element",
            .id = 4,
            .underlying = 0,
            .declaration_kind = TypeDecl::Kind::Alias });
        program.types.records[1].arguments = { GenericArgument { TypeId { 4 } } };
        program.types.records.push_back(program.types.records[2]);
        program.types.records.back().id = 5;
        program.types.records[2] = { .kind = HIRType::Kind::Named,
            .name = "Length",
            .id = 2,
            .underlying = 5,
            .declaration_kind = TypeDecl::Kind::Alias };
    }
    const auto checked = MirVerifier { }.verify(program);
    if (expected.empty()) {
        CHECK(checked.valid());
    } else {
        CHECK_FALSE(checked.valid());
        CHECK(std::ranges::any_of(checked.diagnostics, [&](const MirDiagnostic &diagnostic) {
            return diagnostic.message.find(expected) != std::string::npos;
        }));
    }
}

TEST_CASE("array and constant generic requirements are validated before emission")
{
    struct Case {
        const char *source;
        const char *message;
    };
    const Case cases[] {
        { "func f[N:u8]()u8{return N;} func main(){f[256]();}", "out of range" },
        { "func f[N:u8]()u8{return N;} func g[N:u16]()u8{return f[N]();} func main(){g[256]();}",
            "out of range" },
        { "func f[N:usize]() [N]i32{return [N]i32{1,2};} func main(){f[3]();}",
            "array lengths do not match" },
        { "func f[N:usize](v [N+1]i32){} func main(){f([2]i32{1,2});}", "cannot infer" },
        { "func f[N:usize](a [N]i32,b [N]i32){} func main(){f([1]i32{1},[2]i32{1,2});}",
            "does not match" },
        { "func f[N:bool]()bool{return N;} func main(){f[1]();}", "wrong value kind" },
        { "func f[N:u8]()u8{return N;} func main(){f[i32]();}", "kind does not match" },
        { "func f[T](v T)T{return v;} func main(){f[true](1);}", "kind does not match" },
        { "func f[N:usize]()usize{return N;} func main(){f[1/0]();}", "out of range" },
        { "func f[N:usize]() [N-1]i32 {var a [N-1]i32;return a;} func main(){f[0]();}", "layout" },
        { "type A[N:u8]struct{} type B[N:u16]struct{x A[N]} func main(){var b B[256];}",
            "does not satisfy its bound" },
        { "func main(){var a [18446744073709551615]i64;}", "layout" },
        { "type A struct{x [1]A} func main(){}", "recursive type" },
        { "func main(){a:=[1][]i32{[]i32(nil,0)};print(a==a);}", "equality" },
        { "func f(a [_]i32){} func main(){}", "inferred array length" },
        { "func main(){var a [_]i32;}", "requires an initializer" },
        { "func main(){var a [true]i32;}", "array length" },
    };
    for (const auto &test : cases) {
        CAPTURE(std::string(test.source));
        TemporaryPackage package;
        std::ofstream(package.path() / "main.ryo") << test.source;
        const auto result
            = ryo::compiler::Driver { }.compile({ .project_directory = package.path() });
        REQUIRE_FALSE(result.diagnostics.empty());
        CHECK(std::ranges::any_of(result.diagnostics, [&](const auto &diagnostic) {
            return diagnostic.message.find(test.message) != std::string::npos;
        }));
    }
}

TEST_CASE("integer conversions reject lossy ranges and preserve structural inference")
{
    const char *cases[] {
        "func main(){var a i32 = 1; var b u8 = a;}",
        "func main(){var a i8 = 1; var b u8 = a;}",
        "func main(){var a u16 = 1; var b i16 = a;}",
        "func main(){var a u8 = 1; var b = a + 256;}",
        "func main(){var a = i64(1) + u64(1);}",
        "func main(){var a = i64(1) == u64(1);}",
        "func main(){var a i16 = i16(1) + u16(1);}",
        "func f[T,N:u8](a T)T{return a+N;} func main(){f[i8,1](1);}",
        ("func f[T,E](a T,b E)T{return a+b;} func g[T,E](a T,b E)T{return f(a,b);} "
         "func main(){g(i16(1),u16(1));}"),
        "func f[T](a T,b T)T{return a;} func main(){f(i8(1),i32(2));}",
        "func f[T](a T,b T)T{return a;} func main(){f(i32(1),i8(2));}",
        "func f[T](a T)T{return a;} func main(){var a i64 = f(u8(1));}",
        "func main(){var a [1]u8; var b [1]i32 = a;}",
        "func main(){var a u8 = 1; var b *i32 = &a;}",
        "type Box[T]struct{value T} func main(){var a Box[u8];var b Box[i32]=a;}",
        "type Number i32; func main(){var a Number=Number(1);var b=a+i32(2);}",
    };
    for (const auto source : cases) {
        CAPTURE(std::string(source));
        const auto diagnostics = effect_diagnostics(source);
        REQUIRE(diagnostics.has_value());
        CHECK_FALSE(diagnostics->empty());
    }
}

TEST_CASE("common type failures are distinct from operator requirements")
{
    const std::string sources[] {
        "func main(){ var c = \"text\" + true; }",
        "func foo[A,B](a A,b B){ var c = a + b; } func main(){ foo(\"text\",true); }",
        ("func foo[A,B](a A,b B) A { return a + b; } "
         "func bar[X,Y](x X,y Y) X { return foo(x,y); } func main(){bar(\"text\",true);}"),
        "func foo[A,B](a A,b B){ var c = (a + b) + 1; } func main(){foo(\"text\",true);}",
        ("func foo[A,B](a A,b B) bool { return a == b; } "
         "func main(){foo(i64(1),u64(1));}"),
    };
    for (const auto &source : sources) {
        CAPTURE(source);
        const auto diagnostics = effect_diagnostics(source);
        REQUIRE(diagnostics.has_value());
        REQUIRE(diagnostics->size() == 1);
        const auto &diagnostic = diagnostics->front();
        CHECK(diagnostic.message.starts_with("operands have no common type:"));
        if (source.find("i64") == std::string::npos) {
            CHECK(diagnostic.message.find("`string`") != std::string::npos);
            CHECK(diagnostic.message.find("`bool`") != std::string::npos);
        } else {
            CHECK(diagnostic.message.find("`i64`") != std::string::npos);
            CHECK(diagnostic.message.find("`u64`") != std::string::npos);
        }
        const auto operation = source.find("(a + b)") != std::string::npos ? source.find("(a + b)")
            : source.find("a + b") != std::string::npos                    ? source.find("a + b")
            : source.find("a == b") != std::string::npos ? source.find("a == b")
                                                         : source.find("\"text\" + true");
        CHECK(diagnostic.span.begin_offset == operation);
    }
    for (const auto source : { "func main(){var c = \"a\" + \"b\";}",
             "func foo[A,B](a A,b B){var c = a+b;} func main(){foo(\"a\",\"b\");}" }) {
        const auto diagnostics = effect_diagnostics(source);
        REQUIRE(diagnostics.has_value());
        REQUIRE(diagnostics->size() == 1);
        CHECK(diagnostics->front().message.find("integer") != std::string::npos);
        CHECK(diagnostics->front().message.find("common type:") == std::string::npos);
    }
}

TEST_CASE("failed common computations stop dependent constraint validation")
{
    using namespace ryo::compiler;
    HIRTypeTable types;
    const auto a = types.intern(HIRType { .name = "a" });
    const auto b = types.intern(HIRType { .name = "b" });
    const auto common = types.common_type(a, b);
    TypeSolver solver(types);
    solver.origins = { { { .begin_offset = 10 } }, { { .begin_offset = 20 } } };
    solver.require_integer(common, 0);
    solver.coerce(common, a, 0);
    solver.require_integer(b, 1);
    const auto solution = solver.solve_constraints(solver.unify(), a);
    REQUIRE(solution.errors.size() == 2);
    CHECK(std::ranges::any_of(solution.errors, [&](const auto &error) {
        return error.kind == TypeConstraintError::Kind::NoCommonType
            && error.origins.front().begin_offset == 10 && error.subject == common;
    }));
    CHECK(std::ranges::any_of(solution.errors, [](const auto &error) {
        return error.kind == TypeConstraintError::Kind::NonInteger
            && error.origins.front().begin_offset == 20;
    }));
    CHECK(solution.constraints.entries().empty());
    TypeSolver symbolic(types);
    symbolic.origins = solver.origins;
    HIRType parameter;
    parameter.parameter = 1;
    const auto pending = types.common_type(types.intern(parameter), b);
    symbolic.require_integer(pending, 0);
    const auto deferred = symbolic.solve_constraints(symbolic.unify(), a);
    CHECK(deferred.errors.empty());
    REQUIRE(deferred.constraints.entries().size() == 1);
    CHECK(deferred.constraints.entries()[0].left == pending);
}

TEST_CASE("common type rewrites preserve every supported integer domain")
{
    using namespace ryo::compiler;
    for (const auto pointer_bits : { 32U, 64U }) {
        std::vector<ConstantIntegerType> domains;
        for (const auto sign : { false, true }) {
            for (const auto bits : { 8U, 16U, 32U, 64U })
                domains.push_back({ bits, sign, false });
            domains.push_back({ pointer_bits, sign, true });
        }
        for (const auto a : domains)
            for (const auto b : domains) {
                const auto common = ConstantIntegerType::common(a, b);
                CHECK(common == ConstantIntegerType::common(b, a));
                if (common) {
                    CHECK(ConstantIntegerType::common(*common, a) == common);
                    CHECK(ConstantIntegerType::common(*common, b) == common);
                }
            }
    }
    HIRTypeTable types;
    std::vector<TypeId> integers;
    for (const auto sign : { false, true }) {
        for (const auto bits : { 8U, 16U, 32U, 64U }) {
            HIRType type;
            type.name = std::string(sign ? "i" : "u") + std::to_string(bits);
            const auto id = types.intern(type);
            types.records[id].layout
                = TypeLayoutFacts { .scalar_bits = bits, .scalar_signed = sign };
            integers.push_back(id);
        }
        HIRType type;
        type.name = sign ? "isize" : "usize";
        const auto id = types.intern(type);
        types.records[id].layout = TypeLayoutFacts { .scalar_signed = sign, .pointer_sized = true };
        integers.push_back(id);
    }
    HIRType parameter;
    parameter.parameter = 1;
    const auto a = types.intern(parameter);
    parameter.parameter = 2;
    const auto b = types.intern(parameter);
    parameter.parameter = 3;
    const auto c = types.intern(parameter);
    const auto common = types.common_type(a, b);
    CHECK(types.common_type(b, a) == common);
    CHECK(types.common_type(common, a) == common);
    CHECK(types.common_type(common, b) == common);
    const auto left = types.common_type(common, c);
    const auto right = types.common_type(a, types.common_type(b, c));
    CHECK(left != right);
    for (const auto x : integers)
        for (const auto y : integers) {
            const auto xy = types.common_type(x, y);
            CHECK(types.common_type(xy, x) == xy);
            CHECK(types.common_type(xy, y) == xy);
            for (const auto z : integers) {
                GenericBindings bindings;
                bindings.types = { { 1, x }, { 2, y }, { 3, z } };
                CHECK(TypeSubstitution(types, bindings).apply(left) == types.common_type(xy, z));
                CHECK(TypeSubstitution(types, bindings).apply(right)
                    == types.common_type(x, types.common_type(y, z)));
            }
        }
}

TEST_CASE("normalized constraints merge origins and preserve conversion direction")
{
    using namespace ryo::compiler;
    HIRTypeTable types;
    HIRType parameter;
    parameter.parameter = 1;
    const auto a = types.intern(parameter);
    parameter.parameter = 2;
    const auto b = types.intern(parameter);
    TypeConstraints constraints;
    const SourceSpan first { 0, 10, 15 };
    const SourceSpan second { 1, 20, 25 };
    constraints.add(HIRTypeConstraint::Kind::Equal, a, b, std::span { &first, 1 }, types);
    constraints.add(HIRTypeConstraint::Kind::Equal, b, a, std::span { &second, 1 }, types);
    REQUIRE(constraints.entries().size() == 1);
    CHECK(constraints.entries().front().origins.size() == 2);
    const auto revision = constraints.revision();
    constraints.add(HIRTypeConstraint::Kind::Equal, a, b, std::span { &first, 1 }, types);
    CHECK(constraints.revision() == revision);
    constraints.add(HIRTypeConstraint::Kind::Convertible, a, b, std::span { &first, 1 }, types);
    constraints.add(HIRTypeConstraint::Kind::Convertible, b, a, std::span { &second, 1 }, types);
    REQUIRE(constraints.entries().size() == 3);
    GenericBindings bindings;
    bindings.types.emplace(2, a);
    TypeSubstitution substitution(types, bindings);
    constraints.substitute(types, substitution);
    REQUIRE(constraints.entries().size() == 2);
    CHECK(constraints.entries()[1].origins.size() == 2);
}

TEST_CASE("recursive constraint expansion terminates with a resource diagnostic")
{
    const auto diagnostics
        = effect_diagnostics("func grow[A,B,C](a A,b B,c C){var x=a+b;grow(x,c,a);} "
                             "func main(){grow(i32(1),u8(2),i16(3));}");
    REQUIRE(diagnostics.has_value());
    REQUIRE_FALSE(diagnostics->empty());
    CHECK(std::ranges::any_of(*diagnostics, [](const auto &diagnostic) {
        return diagnostic.message == "generic constraint propagation limit (128 rounds) exceeded";
    }));
}

TEST_CASE("common type identities retain failure through repeated and never operands")
{
    using namespace ryo::compiler;
    HIRTypeTable types;
    HIRType type;
    type.name = "first";
    const auto first = types.intern(type);
    type.name = "second";
    const auto second = types.intern(type);
    type = { };
    type.kind = HIRType::Kind::Never;
    const auto never = types.intern(type);
    const auto failure = types.common_type(first, second);
    CHECK(TypeAnalysis(types).inspect(failure).failed_common == failure);
    CHECK(TypeAnalysis(types).inspect(types.common_type(failure, first)).failed_common == failure);
    CHECK(
        TypeAnalysis(types).inspect(types.common_type(failure, failure)).failed_common == failure);
    CHECK(TypeAnalysis(types).inspect(types.common_type(never, failure)).failed_common == failure);
    const auto copy = types;
    auto independent = copy;
    CHECK(independent.common_type(second, first) == failure);
    CHECK(TypeAnalysis(independent).inspect(failure).failed_common == failure);
}

TEST_CASE("local inference resolves shared computations without expanding their trees")
{
    using namespace ryo::compiler;
    HIRTypeTable types;
    const auto small = types.intern(HIRType { .name = "u8" });
    const auto wide = types.intern(HIRType { .name = "i32" });
    types.records[small].layout = TypeLayoutFacts { .scalar_bits = 8, .scalar_signed = false };
    types.records[wide].layout = TypeLayoutFacts { .scalar_bits = 32, .scalar_signed = true };
    TypeSolver solver(types);
    auto a = solver.variable();
    auto b = solver.variable();
    auto c = solver.variable();
    const auto x = a, y = b, z = c;
    for (unsigned i = 0; i < 80; ++i) {
        const auto next = types.common_type(a, b);
        b = c;
        c = a;
        a = next;
    }
    auto solution = solver.unify();
    CHECK(TypeAnalysis(types).inspect(solution.resolve(a)).inference);
    solution.bind(x, small);
    solution.bind(y, wide);
    solution.bind(z, small);
    CHECK(solution.resolve(a) == wide);
    CHECK_FALSE(TypeAnalysis(types).inspect(solution.resolve(a)).inference);
}
