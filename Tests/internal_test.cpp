#include <ryo/compiler/big_float.hpp>
#include <ryo/compiler/big_int.hpp>
#include <ryo/compiler/control_flow.hpp>
#include <ryo/compiler/driver.hpp>
#include <ryo/compiler/lexer.hpp>
#include <ryo/compiler/parser.hpp>
#include <ryo/compiler/type_checker.hpp>
#include <ryo/compiler/type_solver.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <limits>
#include <random>
#include <sstream>
#include <string>

using ryo::compiler::Driver;
using ryo::compiler::Lexer;
using ryo::compiler::MirBuilder;
using ryo::compiler::MirVerifier;

namespace {

std::string read_fixture(const char *name)
{
    std::ifstream stream(std::filesystem::path(RYO_TEST_FIXTURES) / name);
    REQUIRE(stream.is_open());
    return { std::istreambuf_iterator<char> { stream }, { } };
}

} // namespace

TEST_CASE("MIR dominance agrees with reachability after removing a block")
{
    using namespace ryo::compiler;
    // A fixed seed keeps generated control-flow graphs reproducible.
    // NOLINTNEXTLINE(cert-msc51-cpp)
    std::mt19937 random(731);
    for (unsigned trial = 0; trial < 96; ++trial) {
        MirFunction function;
        const auto count = 2 + trial % 23;
        for (unsigned index = 0; index < count; ++index) {
            MirBlock block;
            block.id = index * 13;
            block.terminator = MirTerminator { MirTerminatorKind::Branch };
            for (unsigned target = 0; target < count; ++target)
                if (random() % 7 == 0)
                    block.terminator->successors.push_back({ .target = target * 13 });
            function.blocks.push_back(std::move(block));
        }
        std::shuffle(function.blocks.begin(), function.blocks.end(), random);
        const MirControlFlow flow(function);
        CHECK(flow.reachable == flow.reachable_from(0));
        for (const auto &removed : function.blocks) {
            std::unordered_set<BlockId> remaining;
            std::vector<BlockId> pending { 0 };
            while (!pending.empty()) {
                const auto id = pending.back();
                pending.pop_back();
                if (id == removed.id || !remaining.insert(id).second)
                    continue;
                for (const auto target : flow.successors.at(id))
                    pending.push_back(target);
            }
            for (const auto &use : function.blocks) {
                INFO(trial, " definition ", removed.id, " use ", use.id);
                const bool expected = removed.id == use.id
                    || (flow.reachable.contains(use.id) && !remaining.contains(use.id));
                CHECK(flow.dominates(removed.id, use.id) == expected);
            }
        }
        CHECK_FALSE(flow.dominates(9999, 0));
        CHECK_FALSE(flow.dominates(9999, 9999));
    }
}

TEST_CASE("MIR dominance handles long paths and unreachable cycles")
{
    using namespace ryo::compiler;
    MirFunction function;
    constexpr BlockId count = 4096;
    for (BlockId id = 0; id < count; ++id) {
        MirBlock block;
        block.id = id;
        block.terminator = MirTerminator { MirTerminatorKind::Branch };
        if (id + 1 < count)
            block.terminator->successors.push_back({ .target = id + 1 });
        function.blocks.push_back(std::move(block));
    }
    function.blocks.back().terminator->successors.push_back({ .target = count / 2 });
    function.blocks.push_back({ .id = count,
        .terminator = MirTerminator { MirTerminatorKind::Branch, { }, { { .target = count } } } });
    std::ranges::reverse(function.blocks);
    const MirControlFlow flow(function);
    CHECK(flow.reachable.size() == count);
    CHECK(flow.dominates(0, count - 1));
    CHECK(flow.dominates(count / 2, count - 1));
    CHECK_FALSE(flow.dominates(count - 1, count / 2));
    CHECK_FALSE(flow.dominates(0, count));
    CHECK(flow.dominates(count, count));
    function.blocks.clear();
    CHECK_FALSE(MirControlFlow(function).dominates(0, 0));
}

TEST_CASE("MIR dominance includes catch unwinding and handler completion edges")
{
    using namespace ryo::compiler;
    MirFunction function;
    function.unwind_entry = 30;
    function.blocks = {
        { .id = 0,
            .instructions = { { .opcode = MirOpcode::HandleBegin, .handler_scope = 42 } },
            .terminator = MirTerminator { MirTerminatorKind::Branch, { }, { { .target = 10 } } } },
        { .id = 10,
            .instructions = { { .opcode = MirOpcode::Call },
                { .opcode = MirOpcode::Catch,
                    .catch_clauses = { { .pattern = { }, .target = 40 } } } },
            .terminator = MirTerminator { MirTerminatorKind::Branch, { }, { { .target = 20 } } } },
        { .id = 20,
            .instructions = { { .opcode = MirOpcode::HandleEnd, .handler_scope = 42 } },
            .terminator = MirTerminator { MirTerminatorKind::Return } },
        { .id = 30, .terminator = MirTerminator { MirTerminatorKind::Unwind } },
        { .id = 40,
            .terminator = MirTerminator { MirTerminatorKind::Branch, { }, { { .target = 20 } } } },
    };
    const MirControlFlow flow(function);
    CHECK(flow.reachable.size() == 5);
    CHECK(flow.dominates(0, 20));
    CHECK_FALSE(flow.dominates(10, 20));
    CHECK(flow.dominates(10, 30));
    CHECK(flow.dominates(10, 40));
    CHECK_FALSE(flow.dominates(40, 20));
}

TEST_CASE("MIR definite initialization preserves joins loops and slot word boundaries")
{
    using namespace ryo::compiler;
    for (const SlotId target : { 0U, 63U, 64U, 127U, 129U }) {
        INFO("slot ", target);
        MirProgram program;
        program.types.records = {
            { .kind = HIRType::Kind::Tuple, .id = 0 },
            { .kind = HIRType::Kind::Named,
                .name = "i32",
                .id = 1,
                .layout = TypeLayoutFacts { .scalar_bits = 32, .scalar_signed = true } },
            { .kind = HIRType::Kind::Pointer,
                .arguments = { GenericArgument { TypeId { 1 } } },
                .id = 2 },
            { .kind = HIRType::Kind::Named,
                .name = "bool",
                .id = 3,
                .layout = TypeLayoutFacts { .scalar_bits = 1,
                    .scalar_signed = false,
                    .scalar_boolean = true } },
        };
        program.types.records[3].declaration_kind = TypeDecl::Kind::NewType;
        MirFunction function;
        function.return_type = 2;
        function.scopes = { { 0, std::nullopt } };
        for (SlotId id = 0; id < 130; ++id)
            function.slots.push_back({ .id = id,
                .root_kind = LocationRootKind::Temporary,
                .root_declaration = id,
                .type = 1 });
        function.blocks = {
            { .id = 0,
                .instructions = {
                    { .id = 0, .opcode = MirOpcode::Constant, .result = 0, .type = 1, .text = "7" },
                    { .id = 1, .opcode = MirOpcode::Constant, .result = 1, .type = 3, .text = "true" },
                },
                .terminator = MirTerminator { MirTerminatorKind::ConditionalBranch,
                    { 1 }, { { .id = 0, .target = 10, .kind = MirEdgeKind::True },
                               { .id = 1, .target = 20, .kind = MirEdgeKind::False } } } },
            { .id = 10,
                .instructions = { { .id = 2, .opcode = MirOpcode::Initialize,
                    .destination = target, .type = 1, .operands = { 0 } } },
                .terminator = MirTerminator {
                    MirTerminatorKind::Branch, { }, { { .id = 2, .target = 30 } } } },
            { .id = 20,
                .instructions = { { .id = 3, .opcode = MirOpcode::Initialize,
                    .destination = target, .type = 1, .operands = { 0 } } },
                .terminator = MirTerminator {
                    MirTerminatorKind::Branch, { }, { { .id = 3, .target = 30 } } } },
            { .id = 30,
                .instructions = { { .id = 4, .opcode = MirOpcode::AddressOf,
                    .result = 2, .type = 2, .slots = { target } } },
                .terminator = MirTerminator { MirTerminatorKind::Return, { 2 } } },
        };
        for (unsigned scenario = 0; scenario < 6; ++scenario) {
            INFO("scenario ", scenario);
            auto candidate = function;
            bool valid = true;
            std::string expected;
            switch (scenario) {
            case 0: // Both branches initialize.
                break;
            case 1: // One branch leaves the temporary uninitialized.
                candidate.blocks[2].instructions.clear();
                valid = false;
                expected = "before definite initialization";
                break;
            case 2: // The loop body cannot initialize a possibly zero-trip loop.
                candidate.blocks[1].terminator->successors.front().target = 0;
                candidate.blocks[2].instructions.clear();
                valid = false;
                expected = "before definite initialization";
                break;
            case 3: // Unreachable predecessors do not remove initialization.
                candidate.blocks.push_back({ .id = 99,
                    .terminator = MirTerminator {
                        MirTerminatorKind::Branch, { }, { { .id = 4, .target = 30 } } } });
                break;
            case 4: // Parameters are initialized at entry.
                candidate.slots[target].root_kind = LocationRootKind::Parameter;
                candidate.parameter_slots = { target };
                candidate.blocks[1].instructions.clear();
                candidate.blocks[2].instructions.clear();
                break;
            case 5: // Structural errors precede data-flow analysis.
                candidate.slots.back().id = 128;
                valid = false;
                break;
            }
            program.functions = { std::move(candidate) };
            const auto checked = MirVerifier::verify(program);
            for (const auto &diagnostic : checked.diagnostics)
                CHECK_MESSAGE(!valid, diagnostic.message);
            CHECK(checked.valid() == valid);
            if (!expected.empty())
                CHECK(std::ranges::any_of(checked.diagnostics, [&](const DiagnosticRecord &item) {
                    return item.message.find(expected) != std::string::npos;
                }));
        }
    }
}

TEST_CASE("effect inference propagates across long forward-reference chains")
{
    using namespace ryo::compiler;
    std::string source = "type Ask effect { value() i32; }\n";
    constexpr unsigned chain_length = 160;
    for (unsigned index = 0; index < chain_length; ++index) {
        source += "func step" + std::to_string(index) + "() i32 { return ";
        source += index + 1 < chain_length ? "step" + std::to_string(index + 1) + "(); }\n"
                                           : "Ask.value(); }\n";
    }
    source += "func main() { let _ = step0() |> () => 7; }\n";
    auto parsed = parse(Lexer::lex(source).tokens);
    REQUIRE(parsed.diagnostics.empty());
    REQUIRE(parsed.source.has_value());
    std::vector<SourceFile> files;
    files.push_back(std::move(*parsed.source));
    auto checked = TypeChecker { files }.check();
    for (const auto &diagnostic : checked.diagnostics)
        INFO(diagnostic.message);
    REQUIRE(checked.diagnostics.empty());
    unsigned checked_steps = 0;
    for (const auto &function : checked.hir_program.functions) {
        if (!function.name.starts_with("step"))
            continue;
        ++checked_steps;
        REQUIRE(function.effect_bounds.size() == 1);
        CHECK(checked.hir_program.types.records[function.effect_bounds.front()].name == "Ask");
    }
    CHECK(checked_steps == chain_length);
    CHECK(verify_hir(checked.hir_program).valid());
}

TEST_CASE("catch clauses retain local storage and control flow in the enclosing function")
{
    using namespace ryo::compiler;
    const std::string source = R"(
        type Fault error { fail(value: i32); }
        func fail() i32 uses {Fault} { Fault.fail(1); }
        func main() {
            var count: i32 = 0;
            while count < 2 {
                let _ = fail() catch Fault.fail(code) => {
                    count += code;
                    if count == 1 { continue; }
                    if count == 2 { break; }
                    if count == 3 { return; }
                    count;
                };
            }
        }
    )";
    auto parsed = parse(Lexer::lex(source).tokens);
    REQUIRE(parsed.source.has_value());
    std::vector<SourceFile> files;
    files.push_back(std::move(*parsed.source));
    auto checked = TypeChecker { files }.check();
    REQUIRE(checked.diagnostics.empty());
    auto &hir = checked.hir_program;
    const auto function_count = hir.functions.size();
    for (const auto &function : hir.functions) {
        CHECK_FALSE(function.closure);
        CHECK(function.captures.empty());
    }
    const auto expression
        = std::ranges::find(hir.expressions, HIRExpressionKind::Catch, &HIRExpression::kind);
    REQUIRE(expression != hir.expressions.end());
    REQUIRE(expression->catch_clauses.size() == 1);
    REQUIRE(expression->catch_clauses.front().parameters.size() == 1);
    const auto verified = verify_hir(hir);
    REQUIRE(verified.valid());

    SUBCASE("clause bodies must refer to valid local expressions")
    {
        expression->catch_clauses.front().body = static_cast<NodeId>(hir.expressions.size());
        CHECK_FALSE(verify_hir(hir).valid());
    }
    SUBCASE("clause pattern parameters must be declared")
    {
        expression->catch_clauses.front().parameters.front().declaration
            = static_cast<DeclarationId>(hir.declarations.size());
        CHECK_FALSE(verify_hir(hir).valid());
    }
    SUBCASE("local catch targets are verified before error lowering")
    {
        auto mir = MirBuilder::lower(*verified.verified);
        REQUIRE(MirVerifier::verify(mir).valid());
        REQUIRE(mir.functions.size() == function_count);
        bool found = false;
        for (auto &function : mir.functions)
            for (auto &block : function.blocks)
                for (auto &instruction : block.instructions)
                    if (instruction.opcode == MirOpcode::Catch) {
                        REQUIRE(instruction.catch_clauses.size() == 1);
                        instruction.catch_clauses.front().target
                            = static_cast<BlockId>(function.blocks.size());
                        found = true;
                    }
        REQUIRE(found);
        CHECK_FALSE(MirVerifier::verify(mir).valid());
    }
    SUBCASE("error lowering resolves local dispatch without introducing callables")
    {
        auto mir = MirBuilder::lower(*verified.verified);
        REQUIRE(collect_monomorphized_mir(mir).empty());
        const auto monomorphized_count = mir.functions.size();
        lower_mir_errors(mir);
        CHECK(MirVerifier::verify(mir).valid());
        REQUIRE(mir.functions.size() == monomorphized_count);
        for (const auto &function : mir.functions)
            for (const auto &block : function.blocks)
                for (const auto &instruction : block.instructions) {
                    CHECK(instruction.opcode != MirOpcode::Catch);
                    CHECK(instruction.catch_clauses.empty());
                }
    }
}

TEST_CASE("error lowering removes local catch installations when no error is raised")
{
    using namespace ryo::compiler;
    const std::string source = R"(
        type Fault error { fail(); }
        func quiet() uses {Fault} {}
        func main() { quiet() catch _ => (); }
    )";
    auto parsed = parse(Lexer::lex(source).tokens);
    REQUIRE(parsed.source.has_value());
    std::vector<SourceFile> files;
    files.push_back(std::move(*parsed.source));
    auto checked = TypeChecker { files }.check();
    REQUIRE(checked.diagnostics.empty());
    const auto hir = verify_hir(checked.hir_program);
    REQUIRE(hir.valid());
    auto mir = MirBuilder::lower(*hir.verified);
    REQUIRE(collect_monomorphized_mir(mir).empty());
    REQUIRE(MirVerifier::verify(mir).valid());
    const auto has_catch = [&] {
        for (const auto &function : mir.functions)
            for (const auto &block : function.blocks)
                for (const auto &instruction : block.instructions)
                    if (instruction.opcode == MirOpcode::Catch)
                        return true;
        return false;
    };
    REQUIRE(has_catch());
    lower_mir_errors(mir);
    CHECK(MirVerifier::verify(mir).valid());
    CHECK_FALSE(has_catch());
}

TEST_CASE("compile-time integers preserve arbitrary precision and conversion bits")
{
    const auto value = ryo::compiler::BigInt::parse("0x10000000000000000");
    REQUIRE(value.has_value());
    CHECK(value->decimal() == "18446744073709551616");
    CHECK_FALSE(value->fits_unsigned(64));
    CHECK(value->truncate(64).is_zero());
}

TEST_CASE("compile-time integers preserve signed arithmetic and bitwise operations")
{
    using ryo::compiler::BigInt;
    for (std::int64_t a = -9; a <= 9; ++a) {
        const BigInt left(a);
        auto copy = left;
        copy = copy + BigInt(0);
        CHECK((-left).decimal() == std::to_string(-a));
        CHECK((~left).decimal() == std::to_string(~a));
        CHECK(left.left_shift(2).decimal() == std::to_string(a * 4));
        const auto shifted = a >= 0 ? a / 4 : -((-a + 3) / 4);
        CHECK(left.arithmetic_shift_right(2).decimal() == std::to_string(shifted));
        for (std::int64_t b = -4; b <= 4; ++b) {
            INFO(a, " and ", b);
            const BigInt right(b);
            CHECK((left + right).decimal() == std::to_string(a + b));
            CHECK((left - right).decimal() == std::to_string(a - b));
            CHECK((left * right).decimal() == std::to_string(a * b));
            CHECK((left & right).decimal() == std::to_string(a & b));
            CHECK((left | right).decimal() == std::to_string(a | b));
            CHECK((left ^ right).decimal() == std::to_string(a ^ b));
            CHECK((left == right) == (a == b));
            CHECK((left != right) == (a != b));
            CHECK((left < right) == (a < b));
            CHECK((left <= right) == (a <= b));
            CHECK((left > right) == (a > b));
            CHECK((left >= right) == (a >= b));
            if (b != 0) {
                CHECK((left / right).decimal() == std::to_string(a / b));
                CHECK((left % right).decimal() == std::to_string(a % b));
            }
        }
        CHECK(copy.decimal() == std::to_string(a));
    }
}

TEST_CASE("compile-time integer conversions preserve bounds and multiword representations")
{
    using ryo::compiler::BigInt;
    const BigInt minimum(std::numeric_limits<std::int64_t>::min());
    CHECK(minimum.decimal() == std::to_string(std::numeric_limits<std::int64_t>::min()));
    CHECK(minimum.fits_signed(64));
    CHECK_FALSE(minimum.fits_signed(63));
    CHECK_FALSE(minimum.to_uint64().has_value());
    CHECK(BigInt(127).fits_signed(8));
    CHECK_FALSE(BigInt(128).fits_signed(8));
    CHECK(BigInt(-128).fits_signed(8));
    CHECK_FALSE(BigInt(-129).fits_signed(8));
    CHECK(BigInt(255).fits_unsigned(8));
    CHECK_FALSE(BigInt(256).fits_unsigned(8));
    CHECK_FALSE(BigInt(-1).fits_unsigned(8));
    CHECK_FALSE(BigInt().fits_signed(0));
    CHECK_FALSE(BigInt().fits_unsigned(0));
    CHECK(BigInt(255).to_unsigned_bounded(255) == 255);
    CHECK_FALSE(BigInt(256).to_unsigned_bounded(255).has_value());
    CHECK_FALSE(BigInt(-1).to_unsigned_bounded(255).has_value());
    const auto maximum = BigInt::parse(std::to_string(std::numeric_limits<std::uint64_t>::max()));
    REQUIRE(maximum.has_value());
    CHECK(maximum->to_uint64() == std::numeric_limits<std::uint64_t>::max());
    CHECK_FALSE((*maximum + BigInt(1)).to_uint64().has_value());
    CHECK(BigInt(-129).truncate(8, true) == BigInt(127));
    CHECK(BigInt(128).truncate(8, true) == BigInt(-128));
    CHECK(BigInt(-1).truncate(8) == BigInt(255));
    CHECK(BigInt(-1).truncate(0).is_zero());
    CHECK(BigInt(-1).words(0).empty());
    const std::vector<std::uint64_t> negative_words { std::numeric_limits<std::uint64_t>::max(),
        1 };
    CHECK(BigInt(-1).words(65) == negative_words);
    const std::vector<std::uint64_t> positive_words { 1, 0, 1 };
    CHECK((BigInt(1).left_shift(128) + BigInt(1)).words(129) == positive_words);
    for (const auto *literal : { "", "___", "0x", "0b2", "invalid" })
        CHECK_FALSE(BigInt::parse(literal).has_value());
}

TEST_CASE("compile-time rational arithmetic preserves exact values and input copies")
{
    using namespace ryo::compiler;
    const auto a = BigFloat::parse("5.5");
    const auto b = BigFloat::parse("2.25");
    REQUIRE(a.has_value());
    REQUIRE(b.has_value());
    auto copy = *a;
    copy = copy.negated().negated();
    const auto add = a->arithmetic(ScalarOperator::Add, *b);
    const auto subtract = a->arithmetic(ScalarOperator::Subtract, *b);
    const auto multiply = a->arithmetic(ScalarOperator::Multiply, *b);
    const auto divide = a->arithmetic(ScalarOperator::Divide, *b);
    const auto remainder = a->arithmetic(ScalarOperator::Remainder, *b);
    const auto negative_remainder = a->negated().arithmetic(ScalarOperator::Remainder, *b);
    REQUIRE(add.has_value());
    REQUIRE(subtract.has_value());
    REQUIRE(multiply.has_value());
    REQUIRE(divide.has_value());
    REQUIRE(remainder.has_value());
    REQUIRE(negative_remainder.has_value());
    CHECK(add->canonical() == "31/4");
    CHECK(subtract->canonical() == "13/4");
    CHECK(multiply->canonical() == "99/8");
    CHECK(divide->canonical() == "22/9");
    CHECK(remainder->canonical() == "1");
    CHECK(negative_remainder->canonical() == "-1");
    CHECK(a->compare(*b) > 0);
    CHECK(b->compare(*a) < 0);
    CHECK(a->compare(copy) == 0);
    CHECK(a->integer() == BigInt(5));
    CHECK(a->negated().integer() == BigInt(-5));
    CHECK_FALSE(a->arithmetic(ScalarOperator::Divide, BigFloat()).has_value());
    CHECK_FALSE(a->arithmetic(ScalarOperator::Remainder, BigFloat()).has_value());
    CHECK(a->rounded(32).integer() == BigInt(5));
    CHECK(copy.canonical() == "11/2");
    CHECK(a->canonical() == "11/2");
    CHECK(b->canonical() == "9/4");
    CHECK(BigFloat(BigInt(-42)).canonical() == "-42");
    for (const auto *literal : { "invalid", "1e+", "1e1000001" })
        CHECK_FALSE(BigFloat::parse(literal).has_value());
}

TEST_CASE("compile-time rational rounding preserves ties subnormals and signed zero")
{
    using namespace ryo::compiler;
    struct Case {
        const char *literal;
        std::uint64_t encoding;
    };
    for (const auto &[literal, encoding] : { Case { "0x1.000001p0", 0x3f800000 },
             Case { "0x1.000003p0", 0x3f800002 }, Case { "0x1p-149", 1 }, Case { "0x1p-150", 0 },
             Case { "0x3p-150", 2 }, Case { "0x1p128", 0x7f800000 } }) {
        INFO(literal);
        const auto exact = BigFloat::parse(literal);
        REQUIRE(exact.has_value());
        const std::vector<std::uint64_t> expected { encoding };
        CHECK(exact->rounded(32).words() == expected);
        CHECK(exact->format() == 0);
    }
    const BigFloat zero;
    const auto negative_zero = zero.negated();
    const std::vector<std::uint64_t> negative_encoding { 0x80000000 };
    CHECK(negative_zero.rounded(32).words() == negative_encoding);
    const auto product = zero.arithmetic(ScalarOperator::Multiply, BigFloat(BigInt(-1)));
    REQUIRE(product.has_value());
    CHECK(product->rounded(32).words() == negative_encoding);
    const auto sum = negative_zero.arithmetic(ScalarOperator::Add, negative_zero);
    REQUIRE(sum.has_value());
    CHECK(sum->rounded(32).words() == negative_encoding);
    CHECK(zero.canonical() == "0");
    CHECK(negative_zero.negated().canonical() == "0");
}

TEST_CASE("numeric literals accept digit separators")
{
    using namespace ryo::compiler;
    const auto lexed = Lexer::lex("1_000 0xff_ff 0b1010_0011 1.234_567 1e1_0 "
                                  "0x_1.8p+1_0");
    REQUIRE(lexed.diagnostics.empty());
    REQUIRE(lexed.tokens.size() == 7);
    CHECK(lexed.tokens[0].kind == TokenKind::Integer);
    CHECK(lexed.tokens[1].kind == TokenKind::Integer);
    CHECK(lexed.tokens[2].kind == TokenKind::Integer);
    CHECK(lexed.tokens[3].kind == TokenKind::Floating);
    CHECK(lexed.tokens[4].kind == TokenKind::Floating);
    CHECK(lexed.tokens[5].kind == TokenKind::Floating);
    const auto decimal = BigInt::parse("1__000_");
    const auto hexadecimal = BigInt::parse("0x_ff_ff");
    const auto binary = BigInt::parse("0b1010_0011");
    REQUIRE(decimal.has_value());
    REQUIRE(hexadecimal.has_value());
    REQUIRE(binary.has_value());
    CHECK(decimal->decimal() == "1000");
    CHECK(hexadecimal->decimal() == "65535");
    CHECK(binary->decimal() == "163");
    const auto decimal_fraction = BigFloat::parse("1.234_567");
    const auto plain_fraction = BigFloat::parse("1.234567");
    const auto decimal_exponent = BigFloat::parse("1e1_0");
    const auto plain_exponent = BigFloat::parse("1e10");
    const auto hexadecimal_float = BigFloat::parse("0x_1.8p+1_0");
    const auto plain_hexadecimal_float = BigFloat::parse("0x1.8p+10");
    REQUIRE(decimal_fraction.has_value());
    REQUIRE(plain_fraction.has_value());
    REQUIRE(decimal_exponent.has_value());
    REQUIRE(plain_exponent.has_value());
    REQUIRE(hexadecimal_float.has_value());
    REQUIRE(plain_hexadecimal_float.has_value());
    CHECK(*decimal_fraction == *plain_fraction);
    CHECK(*decimal_exponent == *plain_exponent);
    CHECK(*hexadecimal_float == *plain_hexadecimal_float);
}

TEST_CASE("numeric separators still require digits")
{
    for (const auto *source : { "0x_", "0b_", "1e_", "1e+_" }) {
        const auto lexed = ryo::compiler::Lexer::lex(source);
        REQUIRE(lexed.diagnostics.size() == 1);
    }
}

TEST_CASE("character literals reject malformed UTF-8 source bytes")
{
    for (const auto *bytes : { "\x80", "\xc2", "\xc2\x41", "\xc0\xaf", "\xe0\x80\xaf",
             "\xf0\x80\x80\xaf", "\xed\xa0\x80", "\xf4\x90\x80\x80", "\xf5\x80\x80\x80" }) {
        const auto source = std::string("'") + bytes + "'";
        const auto lexed = Lexer::lex(source);
        CHECK(lexed.diagnostics.size() == 1);
    }
}

TEST_CASE("unterminated character literals recover at the next line or end of file")
{
    for (const auto *source : { "'", "'\\", "'a\n42", "'a\r\n42" }) {
        const auto lexed = Lexer::lex(source);
        REQUIRE(lexed.diagnostics.size() == 1);
        CHECK(lexed.diagnostics.front().message == "unterminated character literal");
        if (std::string_view(source).ends_with("42")) {
            REQUIRE(lexed.tokens.size() == 2);
            CHECK(lexed.tokens.front().lexeme == "42");
        }
    }
}

TEST_CASE("function literal syntax accepts a bare parameter and requires the fat arrow")
{
    for (const auto *source :
        { "func main() { let f = x => x + 1; }", "func main() { let f = (x) => x + 1; }" }) {
        const auto parsed = ryo::compiler::parse(Lexer::lex(source).tokens);
        CHECK(parsed.source.has_value());
    }
    const auto old = Lexer::lex("func main() { let f = (x) -> x + 1; }");
    CHECK_FALSE(ryo::compiler::parse(old.tokens).source.has_value());
}

TEST_CASE("error is a reserved keyword")
{
    const auto lexed = Lexer::lex("type Failure[E] error { raise(err: E); }");
    REQUIRE(lexed.diagnostics.empty());
    const auto error_token
        = std::ranges::find(lexed.tokens, "error", &ryo::compiler::Token::lexeme);
    REQUIRE(error_token != lexed.tokens.end());
    CHECK(error_token->kind == ryo::compiler::TokenKind::Keyword);
    const auto parsed = ryo::compiler::parse(lexed.tokens);
    CHECK(parsed.source.has_value());
    const auto invalid = ryo::compiler::parse(Lexer::lex("func main() { error := 1; }").tokens);
    CHECK_FALSE(invalid.source.has_value());
}

TEST_CASE("import bindings belong to each checking context and HIR outlives source syntax")
{
    ryo::compiler::HIRProgram hir;
    {
        std::vector<ryo::compiler::SourceFile> files;
        for (const auto *fixture :
            { "imports/main.ryo", "imports/first.ryo", "imports/second.ryo" }) {
            const auto source = read_fixture(fixture);
            auto parsed = ryo::compiler::parse(Lexer::lex(source).tokens);
            REQUIRE(parsed.source.has_value());
            files.push_back(std::move(*parsed.source));
        }
        files[1].module_path = "first";
        files[1].is_root_module = false;
        files[2].module_path = "second";
        files[2].is_root_module = false;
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
    auto mir = MirBuilder::lower(*verified.verified);
    ryo::compiler::analyze_mir_continuations(mir);
    CHECK(ryo::compiler::MirVerifier { }.verify(mir).valid());
}

TEST_CASE("provider specialization computes remaining requirements across the call graph")
{
    using namespace ryo::compiler;
    const auto lexed = Lexer::lex(read_fixture("provider_requirements.ryo"));
    REQUIRE(lexed.diagnostics.empty());
    auto parsed = parse(lexed.tokens);
    REQUIRE(parsed.source.has_value());
    std::vector<SourceFile> files;
    files.push_back(std::move(*parsed.source));
    const auto checked = TypeChecker { files }.check();
    for (const auto &diagnostic : checked.diagnostics)
        MESSAGE(diagnostic.message);
    REQUIRE(checked.diagnostics.empty());
    const auto verified = verify_hir(checked.hir_program);
    REQUIRE(verified.valid());
    auto mir = MirBuilder::lower(*verified.verified);
    REQUIRE(collect_monomorphized_mir(mir).empty());
    simplify_mir_effects(mir);
    REQUIRE(MirVerifier::verify(mir).valid());
    const auto requirements = [&](std::string_view name) {
        const auto function = std::ranges::find(mir.functions, name, &MirFunction::name);
        REQUIRE(function != mir.functions.end());
        std::vector<std::string> row;
        for (const auto effect : function->effect_bounds)
            row.push_back(mir.types.display(effect));
        return row;
    };
    CHECK(requirements("complete").empty());
    CHECK(requirements("actual").empty());
    CHECK(requirements("indirect") == std::vector<std::string> { "Observe[i32]" });
    CHECK(requirements("opaque").empty());
    CHECK(requirements("translated") == std::vector<std::string> { "Fault[i64]" });
    CHECK(requirements("caught").empty());
    CHECK(requirements("fallible_read") == std::vector<std::string> { "Fault[i32]" });
    CHECK(requirements("partial") == std::vector<std::string> { "ChoiceFault" });
    CHECK(requirements("indirect_partial") == std::vector<std::string> { "ChoiceFault" });
    CHECK(requirements("indirect_complete").empty());
    CHECK(requirements("sibling_catches") == std::vector<std::string> { "Fault[i64]" });
    CHECK(requirements("main").empty());
    bool specialized = false;
    for (const auto &function : mir.functions) {
        if (function.name.starts_with("read[") && function.name.ends_with("$providers")) {
            specialized = true;
            if (!function.effect_bounds.empty()) {
                REQUIRE(function.effect_bounds.size() == 1);
                CHECK(mir.types.display(function.effect_bounds.front()) == "Fault[i32]");
            }
        }
    }
    CHECK(specialized);
    bool nested_specialized = false;
    for (const auto &function : mir.functions) {
        if (!function.name.starts_with("observed[") || !function.name.ends_with("$providers"))
            continue;
        nested_specialized = true;
        for (const auto &block : function.blocks)
            for (const auto &instruction : block.instructions) {
                CHECK(instruction.opcode != MirOpcode::Perform);
                CHECK(instruction.opcode != MirOpcode::HandleBegin);
            }
    }
    CHECK(nested_specialized);
}

TEST_CASE("effect contracts and lexical handler selection reach MIR")
{
    const auto lexed = Lexer::lex(read_fixture("effects.ryo"));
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
    auto mir = MirBuilder::lower(*verified.verified);
    ryo::compiler::analyze_mir_continuations(mir);
    const auto mir_verification = MirVerifier::verify(mir);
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
    REQUIRE(binding.operations.size() == 1);
    CHECK(binding.operations.front().entry == 0);
    CHECK(binding.operations.front().name == "value");
    const auto handler = std::ranges::find_if(mir.functions,
        [&](const auto &function) { return function.id == binding.operations.front().function; });
    REQUIRE(handler != mir.functions.end());
    CHECK(handler->role == ryo::compiler::FunctionRole::Handler);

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

TEST_CASE("calls to internally handled effects do not create outward continuations")
{
    using namespace ryo::compiler;
    const std::string source = R"(
        type Ask effect { value() i64; }
        type Answer struct { number: i64 }
        instance Ask for Answer {
            control value(handler: Answer) { return handler.number; }
        }
        func read() i64 uses {Ask} { return Ask.value(); }
        func handled() i64 { return read() |> Answer{number: 42}; }
        func caller() i64 { return handled(); }
        func main() { let result = caller(); }
    )";
    auto parsed = parse(Lexer::lex(source).tokens);
    for (const auto &diagnostic : parsed.diagnostics)
        MESSAGE(diagnostic.message);
    REQUIRE(parsed.source.has_value());
    std::vector<SourceFile> files;
    files.push_back(std::move(*parsed.source));
    const auto checked = TypeChecker { files }.check();
    for (const auto &diagnostic : checked.diagnostics)
        MESSAGE(diagnostic.message);
    REQUIRE(checked.diagnostics.empty());
    const auto verified = verify_hir(checked.hir_program);
    REQUIRE(verified.valid());
    auto mir = MirBuilder::lower(*verified.verified);
    analyze_mir_continuations(mir);
    REQUIRE(MirVerifier::verify(mir).valid());

    const auto function = [&](std::string_view name) -> const MirFunction * {
        const auto found = std::ranges::find(mir.functions, name, &MirFunction::name);
        return found == mir.functions.end() ? nullptr : &*found;
    };
    const auto *read = function("read");
    const auto *handled = function("handled");
    const auto *caller = function("caller");
    REQUIRE(read != nullptr);
    REQUIRE(handled != nullptr);
    REQUIRE(caller != nullptr);
    CHECK(read->has_continuation);
    REQUIRE(read->effect_bounds.size() == 1);
    CHECK(handled->has_continuation);
    CHECK(handled->effect_bounds.empty());
    bool handled_calls_read = false;
    for (const auto &block : handled->blocks)
        for (const auto &instruction : block.instructions)
            if (instruction.opcode == MirOpcode::Call && instruction.callee == read->id)
                handled_calls_read = std::ranges::any_of(
                    handled->continuation_points, [&](const MirContinuationPoint &point) {
                        return point.instruction == instruction.id;
                    });
    REQUIRE(handled_calls_read);
    bool caller_calls_handled = false;
    for (const auto &block : caller->blocks)
        for (const auto &instruction : block.instructions)
            if (instruction.opcode == MirOpcode::Call && instruction.callee == handled->id) {
                caller_calls_handled = true;
                CHECK_FALSE(std::ranges::any_of(
                    caller->continuation_points, [&](const MirContinuationPoint &point) {
                        return point.instruction == instruction.id;
                    }));
            }
    CHECK(caller_calls_handled);
    CHECK(caller->requires_effect_context);
    CHECK_FALSE(caller->has_continuation);
    CHECK(caller->continuation_points.empty());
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

TEST_CASE("type solver preserves function effect identity and directed conversions")
{
    using namespace ryo::compiler;
    HIRTypeTable types;
    const auto unit = types.intern(HIRType { .kind = HIRType::Kind::Tuple });
    const auto first = types.intern(HIRType { .name = "First", .effect_declaration = 1 });
    const auto second = types.intern(HIRType { .name = "Second", .effect_declaration = 2 });
    const std::vector<std::vector<TypeId>> bounds { { }, { first }, { second }, { first, second } };
    std::vector<TypeId> functions;
    functions.reserve(bounds.size());
    for (const auto &effects : bounds)
        functions.emplace_back(types.intern(HIRType { .kind = HIRType::Kind::Function,
            .arguments = { GenericArgument { unit } },
            .function_effects = effects }));

    for (std::size_t source = 0; source < functions.size(); ++source)
        for (std::size_t target = 0; target < functions.size(); ++target)
            for (const bool conversion : { false, true }) {
                CAPTURE(source);
                CAPTURE(target);
                CAPTURE(conversion);
                TypeSolver solver(types);
                solver.origins = { { { .begin_offset = 10 } } };
                if (conversion)
                    solver.coerce(functions[source], functions[target], 0);
                else
                    solver.equate(functions[source], functions[target], 0);
                const auto solution = solver.solve_constraints(solver.unify(), unit);
                const bool compatible = conversion
                    ? std::ranges::all_of(bounds[source],
                          [&](TypeId effect) {
                              return std::ranges::contains(bounds[target], effect);
                          })
                    : source == target;
                CHECK(solution.errors.empty() == compatible);
                if (!compatible) {
                    REQUIRE(solution.errors.size() == 1);
                    CHECK(solution.errors.front().kind
                        == (conversion ? TypeConstraintError::Kind::NotConvertible
                                       : TypeConstraintError::Kind::Conflict));
                    CHECK(solution.errors.front().origins.front().begin_offset == 10);
                }
            }

    for (const auto kind :
        { HIRType::Kind::Pointer, HIRType::Kind::Tuple, HIRType::Kind::Function })
        for (std::size_t source = 0; source < functions.size(); ++source)
            for (std::size_t target = 0; target < functions.size(); ++target) {
                CAPTURE(kind);
                CAPTURE(source);
                CAPTURE(target);
                const auto wrap = [&](TypeId function) {
                    HIRType type { .kind = kind };
                    if (kind == HIRType::Kind::Function)
                        type.arguments.emplace_back(unit);
                    type.arguments.emplace_back(function);
                    return types.intern(type);
                };
                TypeSolver solver(types);
                solver.origins = { { } };
                solver.coerce(wrap(functions[source]), wrap(functions[target]), 0);
                const auto solution = solver.solve_constraints(solver.unify(), unit);
                CHECK(solution.errors.empty() == (source == target));
            }
}

TEST_CASE("MIR verification rejects malformed storage before LLVM lowering")
{
    using namespace ryo::compiler;
    MirProgram program;
    program.types.records.push_back({ .kind = HIRType::Kind::Tuple, .id = 0 });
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
    SUBCASE("only pointer and slice constructors carry access qualifiers")
    {
        program.types.records[1].read_only = true;
        expected = "only pointers and slices carry access qualification";
    }
    SUBCASE("slot access must agree with its storage root")
    {
        program.functions[0].slots[0].read_only = true;
        expected = "incorrect access capability";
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
    SUBCASE("temporaries need initialization before taking their address")
    {
        auto &owner = program.functions[0];
        owner.slots[0].root_kind = LocationRootKind::Temporary;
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
    SUBCASE("nil cannot produce a scalar")
    {
        program.functions[0].blocks[0].instructions[0].opcode = MirOpcode::Null;
        expected = "nil value requires a pointer or slice type";
        HIRProgram hir;
        hir.types = program.types;
        hir.expressions.push_back({ .kind = HIRExpressionKind::Null, .type = 1 });
        const auto checked = verify_hir(hir);
        CHECK_FALSE(checked.valid());
        CHECK(std::ranges::any_of(checked.diagnostics, [&](const DiagnosticRecord &diagnostic) {
            return diagnostic.message.find(expected) != std::string::npos;
        }));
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
    const auto checked = MirVerifier::verify(program);
    CHECK_FALSE(checked.valid());
    CHECK(std::ranges::any_of(checked.diagnostics, [&](const DiagnosticRecord &diagnostic) {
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
    SUBCASE("a read-only pointer cannot construct a writable slice")
    {
        program.types.records[1].read_only = true;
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
    const auto checked = MirVerifier::verify(program);
    if (expected.empty()) {
        CHECK(checked.valid());
    } else {
        CHECK_FALSE(checked.valid());
        CHECK(std::ranges::any_of(checked.diagnostics, [&](const DiagnosticRecord &diagnostic) {
            return diagnostic.message.find(expected) != std::string::npos;
        }));
    }
}

TEST_CASE("MIR range slicing validates source and bounds")
{
    using namespace ryo::compiler;
    MirProgram program;
    const auto integer
        = program.types.intern(HIRType { .kind = HIRType::Kind::Named, .name = "i32" });
    program.types.records[integer].layout
        = TypeLayoutFacts { .scalar_bits = 32, .scalar_signed = true };
    const auto slice = program.types.slice_type(integer);
    MirFunction function;
    function.return_type = slice;
    function.scopes = { { 0, std::nullopt } };
    function.slots = {
        { .id = 0, .root_kind = LocationRootKind::Parameter, .root_declaration = 1, .type = slice },
        { .id = 1,
            .root_kind = LocationRootKind::Parameter,
            .root_declaration = 2,
            .type = integer },
    };
    function.parameter_slots = { 0, 1 };
    MirBlock block;
    block.instructions = {
        { .id = 0, .opcode = MirOpcode::Read, .result = 0, .type = slice, .slots = { 0 } },
        { .id = 1, .opcode = MirOpcode::Read, .result = 1, .type = integer, .slots = { 1 } },
        { .id = 2,
            .opcode = MirOpcode::SliceRange,
            .result = 2,
            .type = slice,
            .operands = { 0, 1 } },
    };
    block.terminator = MirTerminator { .kind = MirTerminatorKind::Return, .operands = { 2 } };
    function.blocks.push_back(block);
    program.functions.push_back(function);
    const auto initial = MirVerifier::verify(program);
    for (const auto &diagnostic : initial.diagnostics)
        MESSAGE(diagnostic.message);
    REQUIRE(initial.valid());
    auto &range = program.functions[0].blocks[0].instructions[2];
    std::string expected;
    SUBCASE("explicit end") { range.operands.push_back(1); }
    SUBCASE("missing start")
    {
        range.operands.resize(1);
        expected = "requires a source, start, and optional end";
    }
    SUBCASE("non-slice source")
    {
        range.operands[0] = 1;
        expected = "slice range source has type";
    }
    SUBCASE("noninteger bound")
    {
        range.operands[1] = 0;
        expected = "bound requires an integer type";
    }
    SUBCASE("result permission cannot differ from source")
    {
        range.type = program.types.slice_type(integer, true);
        expected = "slice range source has type";
    }
    const auto checked = ryo::compiler::MirVerifier::verify(program);
    if (expected.empty())
        CHECK(checked.valid());
    else {
        CHECK_FALSE(checked.valid());
        CHECK(std::ranges::any_of(checked.diagnostics, [&](const DiagnosticRecord &diagnostic) {
            return diagnostic.message.find(expected) != std::string::npos;
        }));
    }
}

namespace {
ryo::compiler::TypeId common_term(
    ryo::compiler::HIRTypeTable &types, ryo::compiler::TypeId left, ryo::compiler::TypeId right)
{
    return type_term(ryo::compiler::TypeNormalizer(types).common(left, right));
}
}

TEST_CASE("failed common computations stop dependent constraint validation")
{
    using namespace ryo::compiler;
    HIRTypeTable types;
    const auto a = types.intern(HIRType { .name = "a" });
    const auto b = types.intern(HIRType { .name = "b" });
    const auto common = common_term(types, a, b);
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
    const auto pending = common_term(types, types.intern(parameter), b);
    symbolic.require_integer(pending, 0);
    const auto deferred = symbolic.solve_constraints(symbolic.unify(), a);
    CHECK(deferred.errors.empty());
    REQUIRE(deferred.constraints.entries().size() == 1);
    CHECK(std::get<UnaryTypeConstraint>(deferred.constraints.entries()[0].payload).subject
        == pending);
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
    const auto common = common_term(types, a, b);
    CHECK(common_term(types, b, a) == common);
    CHECK(common_term(types, common, a) == common);
    CHECK(common_term(types, common, b) == common);
    const auto left = common_term(types, common, c);
    const auto right = common_term(types, a, common_term(types, b, c));
    CHECK(left != right);
    for (const auto x : integers)
        for (const auto y : integers) {
            const auto xy = common_term(types, x, y);
            CHECK(common_term(types, xy, x) == xy);
            CHECK(common_term(types, xy, y) == xy);
            for (const auto z : integers) {
                GenericBindings bindings;
                bindings.types = { { 1, x }, { 2, y }, { 3, z } };
                CHECK(TypeSubstitution(types, bindings).apply(left) == common_term(types, xy, z));
                CHECK(TypeSubstitution(types, bindings).apply(right)
                    == common_term(types, x, common_term(types, y, z)));
            }
        }
}

TEST_CASE("shared type replacement preserves substitution semantics")
{
    using namespace ryo::compiler;
    HIRTypeTable types;
    HIRType type;
    type.name = "item";
    const auto item = types.intern(type);
    type = { };
    type.parameter = 11;
    const auto first = types.intern(type);
    type.parameter = 12;
    const auto second = types.intern(type);
    type.parameter = 13;
    const auto unbound = types.intern(type);
    const std::vector<SymbolId> parameters { 11, 12 };
    GenericBindings bindings;
    bindings.types = { { 11, item }, { 12, item } };
    type = { };
    type.kind = HIRType::Kind::Array;
    type.arguments = { GenericArgument { first } };
    type.array_length.emplace();
    type.array_length->kind = ConstantExpression::Kind::Size;
    type.array_length->type_operand = second;
    const auto array = types.intern(type);
    type = { };
    type.kind = HIRType::Kind::Function;
    type.arguments = { GenericArgument { types.pointer_type(first, true) },
        GenericArgument { types.slice_type(second, true) }, GenericArgument { unbound },
        GenericArgument { array } };
    type.function_effects = { first, second };
    const auto function = types.intern(type);
    TypeSubstitution replacement(types, parameters, item);
    CHECK(replacement.apply(function) == TypeSubstitution(types, bindings).apply(function));
    CHECK(replacement.apply(first) == item);
    CHECK(replacement.apply(second) == item);
    CHECK(replacement.apply(unbound) == unbound);
    CHECK(TypeSubstitution(types, std::span<const SymbolId> { }, item).apply(function) == function);
    // A new owner must not reuse the preceding operation's memoized result.
    CHECK(TypeSubstitution(types, parameters, unbound).apply(first) == unbound);
    CHECK(types.validate().empty());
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
    ConstraintSet constraints;
    const SourceSpan first { 0, 10, 15 };
    const SourceSpan second { 1, 20, 25 };
    constraints.add(
        BinaryTypeConstraint(BinaryTypeConstraint::Kind::Equal, a, b), { first }, types);
    constraints.add(
        BinaryTypeConstraint(BinaryTypeConstraint::Kind::Equal, b, a), { second }, types);
    REQUIRE(constraints.entries().size() == 1);
    CHECK(constraints.entries().front().origins.size() == 2);
    const auto revision = constraints.revision();
    constraints.add(
        BinaryTypeConstraint(BinaryTypeConstraint::Kind::Equal, a, b), { first }, types);
    CHECK(constraints.revision() == revision);
    constraints.add(
        BinaryTypeConstraint(BinaryTypeConstraint::Kind::Convertible, a, b), { first }, types);
    constraints.add(
        BinaryTypeConstraint(BinaryTypeConstraint::Kind::Convertible, b, a), { second }, types);
    REQUIRE(constraints.entries().size() == 3);
    GenericBindings bindings;
    bindings.types.emplace(2, a);
    TypeSubstitution substitution(types, bindings);
    constraints.substitute(types, substitution);
    REQUIRE(constraints.entries().size() == 2);
    CHECK(constraints.entries()[1].origins.size() == 2);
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
    const auto failure = common_term(types, first, second);
    CHECK(std::get<FailedType>(TypeAnalysis(types).inspect(failure).computation).cause == failure);
    CHECK(std::get<FailedType>(
              TypeAnalysis(types).inspect(common_term(types, failure, first)).computation)
              .cause
        == failure);
    CHECK(std::get<FailedType>(
              TypeAnalysis(types).inspect(common_term(types, failure, failure)).computation)
              .cause
        == failure);
    CHECK(std::get<FailedType>(
              TypeAnalysis(types).inspect(common_term(types, never, failure)).computation)
              .cause
        == failure);
    const auto copy = types;
    auto independent = copy;
    CHECK(common_term(independent, second, first) == failure);
    CHECK(std::get<FailedType>(TypeAnalysis(independent).inspect(failure).computation).cause
        == failure);
}

TEST_CASE("type instances follow published definitions across phase boundaries")
{
    using namespace ryo::compiler;
    HIRTypeTable types;
    const auto integer = types.intern(HIRType { .name = "i32" });
    const auto parameter = types.intern(HIRType { .name = "T", .parameter = 2 });
    const auto instance = types.intern(
        HIRType { .name = "Box", .arguments = { GenericArgument { integer } }, .symbol = 1 });
    types.complete_instances();
    CHECK(types.records[instance].fields.empty());

    HIRType definition { .name = "Box",
        .symbol = 1,
        .definition_complete = true,
        .parameters = { GenericParameter { .symbol = 2 } },
        .fields = { HIRField { .name = "value", .type = parameter } } };
    types.define(definition);
    types.complete_instances();
    REQUIRE(types.records[instance].fields.size() == 1);
    CHECK(types.records[instance].fields[0].type == integer);

    // HIR publication adds declaration identities to already checked types.
    definition.declaration = 10;
    definition.fields[0].declaration = 11;
    types.define(definition);
    types.complete_instance(instance);
    CHECK(types.records[instance].declaration == 10);
    CHECK(types.records[instance].fields[0].declaration == 11);
    CHECK(types.intern(
              HIRType { .name = "Box", .arguments = { GenericArgument { integer } }, .symbol = 1 })
        == instance);

    // A copied table owns both its definition state and its pending instances.
    auto copy = types;
    definition.fields[0].declaration = 12;
    copy.define(definition);
    copy.complete_instances();
    CHECK(copy.records[instance].fields[0].declaration == 12);
    CHECK(types.records[instance].fields[0].declaration == 11);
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
        const auto next = common_term(types, a, b);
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
TEST_CASE("driver rejects a missing project directory")
{
    const auto result = Driver::compile({
        .project_directory = "/tmp/ryo-package-that-does-not-exist",
        .output = "/tmp/ryo-output",
    });

    CHECK_FALSE(result.success);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "project directory does not exist");
}

TEST_CASE("interface requirement verification guards generic and concrete IR")
{
    using namespace ryo::compiler;
    const auto source = read_fixture("interface_instances.ryo");
    auto parsed = parse(Lexer::lex(source).tokens);
    REQUIRE(parsed.source.has_value());
    std::vector<SourceFile> files;
    files.push_back(std::move(*parsed.source));
    auto checked = TypeChecker { files }.check();
    REQUIRE(checked.diagnostics.empty());
    auto &hir = checked.hir_program;
    const auto verified = verify_hir(hir);
    REQUIRE(verified.valid());
    auto mir = MirBuilder::lower(*verified.verified);
    REQUIRE(MirVerifier { }.verify(mir).valid());
    auto call = std::ranges::find_if(hir.expressions, [](const auto &expression) {
        return expression.resolved_call && expression.resolved_call->interface_call;
    });
    REQUIRE(call != hir.expressions.end());
    SUBCASE("interface constraints must refer to a parameter of their function")
    {
        auto &function = hir.functions.front();
        const auto unknown = hir.types.intern(HIRType { .parameter = 999999 });
        REQUIRE(hir.instances.entries.size() > 0);
        function.constraints.add(Implements(unknown, hir.instances.entries.front().interface_type),
            { function.span }, hir.types);
        CHECK_FALSE(verify_hir(hir).valid());
    }
    SUBCASE("interface method index must belong to the selected interface")
    {
        std::get<InterfaceMethodCall>(call->resolved_call->interface_call->dispatch).method
            = 999999;
        CHECK_FALSE(verify_hir(hir).valid());
        bool mutated = false;
        for (auto &function : mir.functions)
            for (auto &block : function.blocks)
                for (auto &instruction : block.instructions)
                    if (instruction.interface_call) {
                        std::get<InterfaceMethodCall>(instruction.interface_call->dispatch).method
                            = 999999;
                        mutated = true;
                    }
        REQUIRE(mutated);
        CHECK_FALSE(MirVerifier { }.verify(mir).valid());
    }
    SUBCASE("interface constraints and calls share instance evidence")
    {
        const auto &entry = hir.instances.entries.front();
        const Constraint predicate { Implements(entry.target_type, entry.interface_type), { } };
        CHECK(ConstraintEvaluator(hir.types, &hir.instances).evaluate(predicate).satisfied());
        const auto &owner
            = std::get<InterfaceMethodCall>(call->resolved_call->interface_call->dispatch).owner;
        const Constraint deferred { owner, { } };
        CHECK(ConstraintEvaluator(hir.types, &hir.instances).evaluate(deferred).deferred()
            != nullptr);
        InterfaceInstances empty;
        CHECK(ConstraintEvaluator(hir.types, &empty).evaluate(predicate).failure() != nullptr);
        CHECK(ConstraintEvaluator(hir.types, &empty)
                .evaluate({ BinaryTypeConstraint(BinaryTypeConstraint::Kind::EqualityComparable,
                                entry.target_type, entry.target_type),
                    { } })
                .satisfied());
    }
    SUBCASE("a runtime call requires a resolved target")
    {
        call->resolved_call.reset();
        CHECK_FALSE(verify_hir(hir).valid());
    }
    SUBCASE("invalid requirement signature")
    {
        call->resolved_call->interface_call->parameter_types.clear();
        CHECK_FALSE(verify_hir(hir).valid());
    }
    SUBCASE("invalid instance implementation")
    {
        hir.instances.entries.front().methods.front() = 999999;
        CHECK_FALSE(verify_hir(hir).valid());
    }
    SUBCASE("requirements must be calls and resolve before concrete verification")
    {
        for (auto &function : mir.functions)
            for (auto &block : function.blocks)
                for (auto &instruction : block.instructions)
                    if (instruction.interface_call) {
                        instruction.opcode = MirOpcode::Constant;
                        CHECK_FALSE(MirVerifier { }.verify(mir).valid());
                        CHECK_FALSE(verify_mir_analysis(mir, true, false).valid());
                        return;
                    }
        FAIL("expected a symbolic interface requirement");
    }
    SUBCASE("monomorphization resolves requirements")
    {
        REQUIRE(collect_monomorphized_mir(mir).empty());
        for (const auto &function : mir.functions)
            for (const auto &block : function.blocks)
                for (const auto &instruction : block.instructions)
                    CHECK_FALSE(instruction.interface_call.has_value());
        CHECK(MirVerifier { }.verify(mir).valid());
    }
}

TEST_CASE("MIR independently verifies readonly access and address results")
{
    using namespace ryo::compiler;
    auto parsed = parse(Lexer::lex(read_fixture("readonly.ryo")).tokens);
    REQUIRE(parsed.source.has_value());
    std::vector<SourceFile> files;
    files.push_back(std::move(*parsed.source));
    const auto checked = TypeChecker { files }.check();
    REQUIRE(checked.diagnostics.empty());
    const auto hir = verify_hir(checked.hir_program);
    REQUIRE(hir.valid());
    auto mir = MirBuilder::lower(*hir.verified);
    analyze_mir_continuations(mir);
    REQUIRE(MirVerifier { }.verify(mir).valid());
    auto function = std::ranges::find_if(
        mir.functions, [](const MirFunction &candidate) { return candidate.name == "read"; });
    REQUIRE(function != mir.functions.end());
    auto &instructions = function->blocks.front().instructions;
    const auto read = std::ranges::find_if(instructions, [&](const MirInstruction &instruction) {
        return instruction.opcode == MirOpcode::Read && !instruction.slots.empty()
            && function->slots[instruction.slots.front()].read_only;
    });
    REQUIRE(read != instructions.end());
    std::string expected;
    SUBCASE("access capabilities cannot be forged")
    {
        function->slots[read->slots.front()].read_only = false;
        expected = "incorrect access capability";
    }
    SUBCASE("taking an address cannot strengthen access")
    {
        read->opcode = MirOpcode::AddressOf;
        read->type = mir.types.pointer_type(read->type);
        function->return_type = read->type;
        expected = "incompatible pointee type";
    }
    SUBCASE("writes cannot target readonly storage")
    {
        MirInstruction write;
        write.id = instructions.back().id + 1;
        write.opcode = MirOpcode::Assign;
        write.type = read->type;
        write.destination = read->slots.front();
        write.operands = { *read->result };
        instructions.push_back(write);
        expected = "write targets a read-only location";
    }
    const auto result = MirVerifier::verify(mir);
    CHECK_FALSE(result.valid());
    CHECK(std::ranges::any_of(result.diagnostics, [&](const DiagnosticRecord &diagnostic) {
        return diagnostic.message.find(expected) != std::string::npos;
    }));
}

TEST_CASE("diagnostics map source offsets and render notes to the requested stream")
{
    using namespace ryo::compiler;
    Diagnostic diagnostic;
    diagnostic.file = "input.ryo";
    diagnostic.message = "invalid value";
    diagnostic.source = std::make_shared<const std::string>("first\nsecond\n");
    diagnostic.span = SourceSpan { 0, 6, 12 };
    set_source_location(diagnostic);
    CHECK(diagnostic.line == 2);
    CHECK(diagnostic.column == 1);
    Diagnostic note;
    note.message = "note: declared here";
    diagnostic.notes.push_back(note);
    std::ostringstream stream;
    print_diagnostic(stream, diagnostic);
    CHECK(stream.str()
        == "input.ryo:2:1: invalid value\n"
           "  |\n2 | second\n  | ^^^^^^\nnote: declared here\n");
}

TEST_CASE("structured assignment diagnostics are rendered centrally")
{
    using namespace ryo::compiler;
    const auto source = std::make_shared<const std::string>("values[0] = 1;");
    const auto not_location = attach_source(
        DiagnosticRecord { 0, SourceSpan { 0, 0, 9 }, DiagnosticCode::AssignmentTargetNotLocation },
        "input.ryo", source);
    CHECK(
        not_location.message == "cannot assign to \"values[0]\": it is not an assignable location");

    const auto declared_const = attach_source(
        DiagnosticRecord { 0, SourceSpan { 0, 0, 6 }, DiagnosticCode::AssignmentTargetDeclaredConst,
            DiagnosticArguments { .binding_name = "values" } },
        "input.ryo", source);
    CHECK(declared_const.message == "cannot assign to \"values\": it is declared const");

    const auto read_only = attach_source(
        DiagnosticRecord { 0, SourceSpan { 0, 0, 9 }, DiagnosticCode::AssignmentTargetReadOnly },
        "input.ryo", source);
    CHECK(read_only.message == "cannot assign to \"values[0]\": it is read-only");
}

TEST_CASE("diagnostics render an empty first source line")
{
    using namespace ryo::compiler;
    Diagnostic diagnostic;
    diagnostic.message = "expected expression";
    diagnostic.source = std::make_shared<const std::string>("\n");
    diagnostic.span = SourceSpan { 0, 0, 0 };
    set_source_location(diagnostic);
    std::ostringstream stream;
    print_diagnostic(stream, diagnostic);
    CHECK(stream.str() == "expected expression\n  |\n1 | \n  | ^\n");
}

TEST_CASE("lexical and parse diagnostics share source attachment and phase metadata")
{
    using namespace ryo::compiler;
    const auto lexical = Lexer::lex("\n` ");
    REQUIRE(lexical.diagnostics.size() == 1);
    CHECK(lexical.diagnostics.front().phase == DiagnosticPhase::Lexer);
    const auto located = attach_source(
        lexical.diagnostics.front(), "input.ryo", std::make_shared<const std::string>("\n` "));
    REQUIRE(located.span.has_value());
    CHECK(located.span->begin_offset == 1);
    CHECK(located.line == 2);
    CHECK(located.column == 1);

    const auto parsed = parse(Lexer::lex("func main() { var ; }").tokens);
    REQUIRE(parsed.diagnostics.size() == 1);
    CHECK(parsed.diagnostics.front().phase == DiagnosticPhase::Parser);
    const auto syntax = attach_source(parsed.diagnostics.front(), "input.ryo",
        std::make_shared<const std::string>("func main() { var ; }"));
    REQUIRE(syntax.span.has_value());
    CHECK(syntax.span->begin_offset == 18);
}

TEST_CASE("related diagnostic origins retain file identity and structured severity")
{
    using namespace ryo::compiler;
    const std::vector<std::filesystem::path> files { "a.ryo", "b.ryo" };
    const std::vector<std::shared_ptr<const std::string>> sources {
        std::make_shared<const std::string>("a"), std::make_shared<const std::string>("b")
    };
    DiagnosticRecord record(DiagnosticPhase::MIR, SourceSpan { 0, 0, 1 }, "invalid operation");
    record.related_origins.push_back({ 1, 0, 1 });
    const auto diagnostic = locate_diagnostic(record, files, sources, "fallback");
    CHECK(diagnostic.phase == DiagnosticPhase::MIR);
    REQUIRE(diagnostic.notes.size() == 1);
    CHECK(diagnostic.notes.front().file == "b.ryo");
    CHECK(diagnostic.notes.front().severity == DiagnosticSeverity::Note);
}

TEST_CASE("generic constant evaluation survives source and checker lifetimes")
{
    using namespace ryo::compiler;
    HIRProgram hir;
    {
        const std::string source = R"(
            const size(T, N: usize): usize = sizeof(T) + N;
            func value[T, N: usize]() usize { return size(T, N); }
            func main() { let result = value[u32, 5](); }
        )";
        auto parsed = parse(Lexer::lex(source).tokens);
        REQUIRE(parsed.source.has_value());
        std::vector<SourceFile> files;
        files.emplace_back(std::move(*parsed.source));
        auto result = TypeChecker { files }.check();
        REQUIRE(result.diagnostics.empty());
        hir = std::move(result.hir_program);
    }
    const auto verified = verify_hir(hir);
    REQUIRE(verified.valid());
    auto mir = MirBuilder::lower(*verified.verified);
    CHECK(collect_monomorphized_mir(mir).empty());
    analyze_mir_continuations(mir);
    CHECK(MirVerifier { }.verify(mir).valid());
}

TEST_CASE("predicate substitution normalizes mixed obligations and preserves origins")
{
    using namespace ryo::compiler;
    static_assert(
        !std::is_constructible_v<BinaryTypeConstraint, BinaryTypeConstraint::Kind, TypeId>);
    static_assert(!std::is_constructible_v<BinaryConstantConstraint, BinaryConstantConstraint::Kind,
        ConstantExpression>);
    static_assert(!std::is_constructible_v<Implements, TypeId>);
    static_assert(!std::is_constructible_v<Representable, ConstantExpression>);
    HIRTypeTable types;
    const auto variable = types.intern(HIRType { .parameter = 1 });
    const auto concrete = types.intern(HIRType { .name = "Item" });
    const auto other = types.intern(HIRType { .name = "Other" });
    GenericBindings bindings;
    bindings.types.emplace(1, concrete);
    TypeSubstitution substitution(types, bindings);
    ConstraintSet constraints;
    constraints.add(Implements(variable, other), { { .begin_offset = 1 } }, types);
    constraints.add(Implements(concrete, other), { { .begin_offset = 2 } }, types);
    constraints.add(
        BinaryTypeConstraint(BinaryTypeConstraint::Kind::Equal, other, variable), { }, types);
    constraints.add(
        BinaryTypeConstraint(BinaryTypeConstraint::Kind::Equal, concrete, other), { }, types);
    constraints.add(Representable(ConstantExpression::parameter_value(4), variable), { }, types);
    constraints.substitute(types, substitution);
    REQUIRE(constraints.entries().size() == 3);
    const auto &first = constraints.entries().front();
    CHECK(std::get<Implements>(first.payload).subject == concrete);
    CHECK(first.origins.size() == 2);
    CHECK(std::get<Representable>(constraints.entries().back().payload).type == concrete);
}

TEST_CASE("constraint evaluation distinguishes unresolved inputs from failed computations")
{
    using namespace ryo::compiler;
    HIRTypeTable types;
    const auto a = types.intern(HIRType { .name = "A" });
    const auto b = types.intern(HIRType { .name = "B" });
    const auto common = common_term(types, a, b);
    const auto parameter = types.intern(HIRType { .parameter = 1 });
    TypeSolver solver(types);
    const auto variable = solver.variable();
    ConstraintEvaluator evaluator(types);
    const auto equal = [&](TypeId x, TypeId y) {
        return evaluator.evaluate(
            { BinaryTypeConstraint(BinaryTypeConstraint::Kind::Equal, x, y), { } });
    };
    CHECK(equal(a, a).satisfied());
    const auto mismatch = equal(a, b);
    REQUIRE(mismatch.failure());
    CHECK(mismatch.failure()->reason == ConstraintFailure::TypeMismatch);
    const auto failed = equal(common, common);
    REQUIRE(failed.failure());
    CHECK(failed.failure()->failed_common == common);
    const auto pending = equal(variable, parameter);
    REQUIRE(pending.deferred());
    CHECK(pending.deferred()->inference);
    CHECK(pending.deferred()->rigid);
    CHECK(pending.deferred()->types.size() == 2);
    const auto constant
        = evaluator.evaluate({ Representable(ConstantExpression::parameter_value(7), a), { } });
    REQUIRE(constant.deferred());
    CHECK(constant.deferred()->rigid);
    REQUIRE(constant.deferred()->constants.size() == 1);
    CHECK(constant.deferred()->constants.front().parameter == 7);
}

TEST_CASE("equality evidence waits for unresolved operand types")
{
    using namespace ryo::compiler;
    HIRTypeTable types;
    TypeSolver solver(types);
    solver.origins = { { { .begin_offset = 1 } } };
    auto operand = solver.variable();
    solver.require_equality_comparable(operand, operand, 0);
    auto solution
        = solver.solve_constraints(solver.unify(), types.intern(HIRType { .name = "i32" }));
    CHECK(solution.errors.empty());
    CHECK(solution.constraints.entries().size() == 1);
}

TEST_CASE("inference resolves dependent common types in function effects")
{
    using namespace ryo::compiler;
    HIRTypeTable types;
    TypeSolver solver(types);
    solver.origins = { { { } } };
    const auto variable = solver.variable();
    const auto item = types.intern(HIRType { .name = "Item" });
    const auto effect = types.intern(
        HIRType { .arguments = { GenericArgument(common_term(types, variable, item)) },
            .effect_declaration = 1 });
    const auto function = types.intern(HIRType { .kind = HIRType::Kind::Function,
        .arguments = { GenericArgument(item) },
        .function_effects = { effect } });
    solver.equate(variable, item, 0);
    const auto solution = solver.unify();
    REQUIRE(solution.errors.empty());
    const auto resolved = solution.resolve(function);
    CHECK_FALSE(TypeAnalysis(types).inspect(resolved).inference);
    const auto bound = types.records[resolved].function_effects.front();
    CHECK(types.records[bound].arguments.front().type_id() == item);
}

TEST_CASE("inference rejects recursive bindings through function effects")
{
    using namespace ryo::compiler;
    HIRTypeTable types;
    TypeSolver solver(types);
    solver.origins = { { { } } };
    const auto variable = solver.variable();
    const auto effect = types.intern(
        HIRType { .arguments = { GenericArgument(variable) }, .effect_declaration = 1 });
    const auto function = types.intern(HIRType { .kind = HIRType::Kind::Function,
        .arguments = { GenericArgument(types.intern(HIRType { .name = "Item" })) },
        .function_effects = { effect } });
    solver.equate(variable, function, 0);
    const auto solution = solver.unify();
    REQUIRE(solution.errors.size() == 1);
    CHECK(solution.errors.front().kind == TypeConstraintError::Kind::Conflict);
}

TEST_CASE("common type normalization preserves the failing subexpression")
{
    using namespace ryo::compiler;
    HIRTypeTable types;
    const auto a = types.intern(HIRType { .name = "A" });
    const auto b = types.intern(HIRType { .name = "B" });
    const auto t = types.intern(HIRType { .parameter = 1 });
    TypeNormalizer normalizer(types);
    const auto symbolic = normalizer.common(t, a);
    CHECK(std::holds_alternative<UnresolvedType>(symbolic));
    const auto resolved = normalizer.common(t, t);
    CHECK(std::get<ResolvedType>(resolved).type == t);
    GenericBindings bindings;
    bindings.types.emplace(1, b);
    const auto substituted
        = TypeSubstitution(types, bindings).apply(std::get<UnresolvedType>(symbolic).type);
    const auto failed = normalizer.common(a, b);
    CHECK(std::get<FailedType>(failed).cause == substituted);
    CHECK(std::get<FailedType>(normalizer.common(substituted, t)).cause == substituted);
}

TEST_CASE("type interning checks copied and imported constructors against the local table")
{
    using namespace ryo::compiler;
    HIRTypeTable source, target;
    const auto a = source.intern(HIRType { .symbol = 1 });
    const auto b = source.intern(HIRType { .symbol = 2 });
    const auto pointer = source.pointer_type(a);
    const auto local_b = target.intern(HIRType { .symbol = 2 });
    const auto local_a = target.intern(HIRType { .symbol = 1 });
    const auto other = target.pointer_type(local_b);
    REQUIRE(other == pointer);
    TypeImport import(source, target);
    const auto imported = import.apply(pointer);
    CHECK(imported != other);
    CHECK(imported == target.pointer_type(local_a));

    auto copy = source.records[pointer];
    copy.read_only = true;
    CHECK(source.intern(copy) == source.pointer_type(a, true));
    copy.arguments.front() = GenericArgument { b };
    CHECK(source.intern(copy) == source.pointer_type(b, true));

    HIRType instance { .arguments = { GenericArgument { a } }, .symbol = 3 };
    const auto first = source.intern(instance);
    instance = source.records[first];
    instance.arguments.front() = GenericArgument { b };
    const auto second = source.intern(instance);
    CHECK(first != second);
    CHECK(source.records[first].arguments.front().type_id() == a);
    CHECK(source.records[second].arguments.front().type_id() == b);
}

TEST_CASE("common type identity survives import with reversed type indices")
{
    using namespace ryo::compiler;
    HIRTypeTable source, target;
    const auto a = source.intern(HIRType { .parameter = 1 });
    const auto b = source.intern(HIRType { .parameter = 2 });
    TypeImport import_types(source, target);
    const auto second = import_types.apply(b);
    const auto first = import_types.apply(a);
    CHECK(import_types.apply(common_term(source, a, b)) == common_term(target, first, second));
}

TEST_CASE("deferred constant constraints retain dependencies inside expressions")
{
    using namespace ryo::compiler;
    HIRTypeTable types;
    const auto sum = ConstantExpression::binary(ScalarOperator::Add,
        ConstantExpression::parameter_value(1), ConstantExpression::variable(2));
    const auto result = ConstraintEvaluator(types).evaluate(
        { UnaryConstantConstraint(UnaryConstantConstraint::Kind::Defined, sum), { } });
    REQUIRE(result.deferred());
    CHECK(result.deferred()->constants.size() == 1);
    CHECK(result.deferred()->rigid);
    CHECK(result.deferred()->inference);
}

TEST_CASE("a concrete mismatch overrides earlier deferred type operands")
{
    using namespace ryo::compiler;
    HIRTypeTable types;
    const auto a = types.intern(HIRType { .name = "A" });
    const auto b = types.intern(HIRType { .name = "B" });
    const auto t = types.intern(HIRType { .parameter = 1 });
    const auto pair = [&](TypeId x, TypeId y) {
        return types.intern(HIRType { .kind = HIRType::Kind::Tuple,
            .arguments = { GenericArgument(x), GenericArgument(y) } });
    };
    const auto result = ConstraintEvaluator(types).evaluate(
        { BinaryTypeConstraint(BinaryTypeConstraint::Kind::Convertible, pair(t, a), pair(a, b)),
            { } });
    REQUIRE(result.failure());
    CHECK(result.failure()->reason == ConstraintFailure::NotConvertible);
}

TEST_CASE("deferred interface lookup retains the subject dependencies")
{
    using namespace ryo::compiler;
    HIRTypeTable types;
    const auto subject = types.intern(HIRType { .parameter = 1 });
    const auto bound = types.intern(HIRType { .name = "Bound" });
    const auto result = ConstraintEvaluator(types).evaluate({ Implements(subject, bound), { } });
    REQUIRE(result.deferred());
    CHECK(result.deferred()->rigid);
    CHECK(result.deferred()->types == std::vector<TypeId> { subject });
}

TEST_CASE("generic instance probes keep temporary inference terms local")
{
    using namespace ryo::compiler;
    HIRTypeTable types;
    const auto bound = types.intern(HIRType { .symbol = 10 });
    const auto t = types.intern(HIRType { .parameter = 1 });
    const auto item = types.intern(HIRType { .symbol = 11 });
    const auto other = types.intern(HIRType { .symbol = 12 });
    const auto pair = [&](TypeId a, TypeId b) {
        return types.intern(HIRType { .kind = HIRType::Kind::Tuple,
            .arguments = { GenericArgument(a), GenericArgument(b) } });
    };
    InterfaceInstances instances;
    InterfaceInstance pattern;
    pattern.interface_type = bound;
    pattern.target_type = pair(t, t);
    pattern.parameters.emplace_back(GenericParameter { .symbol = 1 });
    instances.entries.push_back(pattern);
    InterfaceInstance concrete;
    concrete.interface_type = bound;
    concrete.target_type = pair(item, item);
    instances.entries.push_back(concrete);
    const auto mismatch = pair(item, other);
    const auto count = types.records.size();
    SUBCASE("failed lookup") { CHECK(instances.find(types, bound, mismatch).empty()); }
    SUBCASE("repeated successful lookup")
    {
        for (int i = 0; i < 3; ++i) {
            const auto matches = instances.find(types, bound, concrete.target_type);
            REQUIRE(matches.size() == 2);
            REQUIRE(matches.front().arguments.size() == 1);
            CHECK(matches.front().arguments.front().type_id() == item);
        }
    }
    SUBCASE("overlap") { CHECK(instances.overlaps(types, 0, 1)); }
    CHECK(types.records.size() == count);
    CHECK(std::ranges::none_of(
        types.records, [](const HIRType &type) { return type.kind == HIRType::Kind::Inference; }));
}

TEST_CASE("inference in aggregate constant types is visible at the checking boundary")
{
    using namespace ryo::compiler;
    HIRTypeTable types;
    TypeSolver solver(types);
    const auto variable = solver.variable();
    auto value = ConstantExpression::aggregate_value(types.pointer_type(variable), { });
    const auto term
        = types.intern(HIRType { .arguments = { GenericArgument(value) }, .symbol = 1 });
    CHECK(TypeAnalysis(types).inspect(term).inference);
}
