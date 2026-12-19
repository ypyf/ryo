#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <ryo/compiler/compile_time_value.hpp>
#include <ryo/compiler/limits.hpp>
#include <ryo/compiler/scalar_operator.hpp>
#include <ryo/compiler/source_location.hpp>

namespace ryo::compiler {

struct ConstantEvaluationLimits {
    std::size_t depth = limits::default_constant_evaluation_depth;
    std::size_t work = limits::default_constant_evaluation_work;
    std::size_t instances = limits::default_constant_evaluation_instances;
    std::size_t memory = limits::default_constant_evaluation_memory;
};

struct ConstantIntegerType {
    unsigned bits = 0;
    bool is_signed = false;
    bool pointer_sized = false;
    bool operator==(const ConstantIntegerType &) const = default;
    [[nodiscard]] bool converts_to(const ConstantIntegerType &target) const
    {
        return is_signed == target.is_signed ? bits <= target.bits
                                             : !is_signed && target.is_signed && bits < target.bits;
    }
    [[nodiscard]] static std::optional<ConstantIntegerType> common(
        ConstantIntegerType left, ConstantIntegerType right)
    {
        if (left == right)
            return left;
        if (left.converts_to(right) && !right.converts_to(left))
            return right;
        if (right.converts_to(left) && !left.converts_to(right))
            return left;
        if (left.converts_to(right)) {
            left.pointer_sized = false;
            return left;
        }
        for (const auto width : { 8U, 16U, 32U, 64U }) {
            const ConstantIntegerType candidate { width, true, false };
            if (left.converts_to(candidate) && right.converts_to(candidate))
                return candidate;
        }
        return std::nullopt;
    }
};

struct ConstantExpression {
    enum class Kind {
        Integer,
        Floating,
        Boolean,
        String,
        Parameter,
        Variable,
        Unary,
        Binary,
        Convert,
        Contextual,
        Size,
        Alignment,
        TypeIdentity,
        Aggregate,
        Pack,
        Deferred,
        Application,
        Projection,
        Slice,
        Invalid
    } kind = Kind::Integer;
    BigInt integer;
    BigFloat floating;
    std::optional<unsigned> float_type;
    std::optional<ConstantIntegerType> integer_type;
    bool string_type = false;
    bool boolean = false;
    std::string bytes;
    bool typed = false;
    std::uint32_t parameter = 0;
    std::optional<std::uint32_t> type_operand;
    ScalarOperator operation = ScalarOperator::None;
    std::shared_ptr<const ConstantExpression> left;
    std::shared_ptr<const ConstantExpression> right;
    // Slice uses left for the source, right for the start, and elements[0]
    // for an explicit end. An absent end means the source length.
    // Aggregate constants stay symbolic rather than being forced through
    // CompileTimeValue's scalar representation.
    std::uint32_t aggregate_type = 0;
    std::vector<std::shared_ptr<const ConstantExpression>> elements;
    std::vector<std::string> member_names;
    std::string variant_name;
    // A symbolic application carries declaration identity, complete arguments,
    // and its result contract. It is resolved by the compilation semantic service.
    // TypeIdentity uses two type arguments and no value elements.
    std::vector<std::optional<std::uint32_t>> argument_types;
    std::optional<std::uint32_t> result_type;
    SourceSpan application_span;

    static ConstantExpression float_value(BigFloat value);
    static ConstantExpression integer_value(BigInt value);
    static ConstantExpression boolean_value(bool value);
    static ConstantExpression string_value(std::string value);
    static ConstantExpression aggregate_value(std::uint32_t type,
        std::vector<ConstantExpression> values, std::vector<std::string> names = { },
        std::string variant = { });
    static ConstantExpression from_value(const CompileTimeValue &value);
    enum class Category { Integer, Boolean, String, Floating, Aggregate };
    [[nodiscard]] Category category() const;
    [[nodiscard]] bool is_typed() const;
    static ConstantExpression parameter_value(std::uint32_t id);
    static ConstantExpression variable(std::uint32_t id);
    [[nodiscard]] bool dependent() const;
    [[nodiscard]] bool is_boolean() const;
    static ConstantExpression unary(ScalarOperator operation, ConstantExpression operand);
    static ConstantExpression binary(
        ScalarOperator operation, ConstantExpression left, ConstantExpression right);
    [[nodiscard]] bool operator==(const ConstantExpression &other) const;
    [[nodiscard]] std::string canonical() const;
    [[nodiscard]] std::string identity() const;
};

using ConstantBindings = std::unordered_map<std::uint32_t, ConstantExpression>;

[[nodiscard]] std::optional<CompileTimeValue> evaluate(const ConstantExpression &expression);
[[nodiscard]] ConstantExpression substitute_constant(
    const ConstantExpression &expression, const ConstantBindings &bindings);
[[nodiscard]] std::optional<BigInt> concrete_integer(const ConstantExpression &expression);

} // namespace ryo::compiler
