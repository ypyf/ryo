#include <ryo/compiler/constant_expression.hpp>

#include <algorithm>

namespace ryo::compiler {

ConstantExpression ConstantExpression::float_value(BigFloat value)
{
    ConstantExpression result;
    result.kind = Kind::Floating;
    if (value.format())
        result.float_type = value.format();
    result.floating = std::move(value);
    return result;
}

ConstantExpression ConstantExpression::integer_value(BigInt value)
{
    ConstantExpression result;
    result.kind = Kind::Integer;
    result.integer = std::move(value);
    return result;
}

ConstantExpression ConstantExpression::boolean_value(bool value)
{
    ConstantExpression result;
    result.kind = Kind::Boolean;
    result.boolean = value;
    return result;
}

ConstantExpression ConstantExpression::parameter_value(std::uint32_t id)
{
    ConstantExpression result;
    result.kind = Kind::Parameter;
    result.parameter = id;
    return result;
}

ConstantExpression ConstantExpression::variable(std::uint32_t id)
{
    auto result = parameter_value(id);
    result.kind = Kind::Variable;
    return result;
}

bool ConstantExpression::dependent() const
{
    return kind == Kind::Application || kind == Kind::Deferred || kind == Kind::Parameter
        || kind == Kind::Variable || kind == Kind::Size || kind == Kind::Alignment
        || kind == Kind::TypeIdentity || (left && left->dependent())
        || (right && right->dependent())
        || std::any_of(elements.begin(), elements.end(),
            [](const auto &element) { return element && element->dependent(); });
}

ConstantExpression ConstantExpression::string_value(std::string value)
{
    ConstantExpression result;
    result.kind = Kind::String;
    result.bytes = std::move(value);
    return result;
}

ConstantExpression ConstantExpression::aggregate_value(std::uint32_t type,
    std::vector<ConstantExpression> values, std::vector<std::string> names, std::string variant)
{
    ConstantExpression result;
    result.kind = Kind::Aggregate;
    result.aggregate_type = type;
    result.member_names = std::move(names);
    result.variant_name = std::move(variant);
    result.elements.reserve(values.size());
    for (auto &value : values)
        result.elements.push_back(std::make_shared<const ConstantExpression>(std::move(value)));
    result.typed = true;
    return result;
}

ConstantExpression ConstantExpression::from_value(const CompileTimeValue &value)
{
    if (const auto *floating = std::get_if<BigFloat>(&value))
        return float_value(*floating);
    if (const auto *integer = std::get_if<BigInt>(&value))
        return integer_value(*integer);
    if (const auto *boolean = std::get_if<bool>(&value))
        return boolean_value(*boolean);
    if (const auto *string = std::get_if<std::string>(&value))
        return string_value(*string);
    return float_value(std::get<BigFloat>(value));
}

ConstantExpression::Category ConstantExpression::category() const
{
    if (kind == Kind::Projection && !elements.empty())
        return elements.front()->category();
    if (kind == Kind::Application && left)
        return left->category();
    if (kind == Kind::Aggregate)
        return Category::Aggregate;
    if (kind == Kind::String || kind == Kind::Slice || (kind == Kind::Parameter && string_type))
        return Category::String;
    if (kind == Kind::Boolean || kind == Kind::TypeIdentity
        || (kind == Kind::Parameter && !integer_type && !string_type)
        || (kind == Kind::Unary && operation == ScalarOperator::LogicalNot)
        || (kind == Kind::Binary && operation >= ScalarOperator::Equal))
        return Category::Boolean;
    if (kind == Kind::Binary && left && left->category() == Category::String)
        return Category::String;
    if (float_type || kind == Kind::Floating)
        return Category::Floating;
    if (kind == Kind::Convert || kind == Kind::Contextual)
        return Category::Integer;
    if ((left && left->category() == Category::Floating)
        || (right && right->category() == Category::Floating))
        return Category::Floating;
    return Category::Integer;
}

bool ConstantExpression::is_boolean() const { return category() == Category::Boolean; }

bool ConstantExpression::is_typed() const
{
    return typed || integer_type.has_value() || float_type.has_value() || kind == Kind::Parameter
        || kind == Kind::Size || kind == Kind::Alignment || (left && left->is_typed())
        || (right && right->is_typed()) || kind == Kind::Aggregate;
}

ConstantExpression ConstantExpression::unary(ScalarOperator operation, ConstantExpression operand)
{
    ConstantExpression result;
    result.kind = Kind::Unary;
    result.operation = operation;
    result.left = std::make_shared<const ConstantExpression>(std::move(operand));
    return result;
}

ConstantExpression ConstantExpression::binary(
    ScalarOperator operation, ConstantExpression left, ConstantExpression right)
{
    ConstantExpression result;
    result.kind = Kind::Binary;
    result.operation = operation;
    result.left = std::make_shared<const ConstantExpression>(std::move(left));
    result.right = std::make_shared<const ConstantExpression>(std::move(right));
    return result;
}

std::string ConstantExpression::canonical() const
{
    const auto suffix = float_type ? ":f" + std::to_string(*float_type)
        : integer_type             ? ":" + std::to_string(integer_type->bits)
            + (integer_type->is_signed ? "s" : "u") + (integer_type->pointer_sized ? "p" : "")
                       : "";
    switch (kind) {
    case Kind::Floating:
        return "f(" + floating.canonical() + ")" + suffix;
    case Kind::Integer:
        return "i(" + integer.decimal() + ")" + suffix;
    case Kind::Boolean:
        return boolean ? "b(1)" : "b(0)";
    case Kind::String:
        return "s(" + std::to_string(bytes.size()) + ":" + bytes + ")";
    case Kind::Aggregate: {
        std::string result = "a(" + std::to_string(aggregate_type) + ":" + variant_name;
        for (std::size_t index = 0; index < elements.size(); ++index) {
            result += ',';
            if (index < member_names.size())
                result += member_names[index] + "=";
            result += elements[index]->canonical();
        }
        return result + ")";
    }
    case Kind::Parameter:
        return "p(" + std::to_string(parameter)
            + (string_type         ? ":s"
                    : integer_type ? ":i"
                                   : ":b")
            + ")";
    case Kind::Variable:
        return "v(" + std::to_string(parameter) + ")";
    case Kind::Contextual:
        return "context(" + left->canonical() + ")" + suffix;
    case Kind::Convert:
        return "cast(" + left->canonical() + ")" + suffix;
    case Kind::Size:
        return "sizeof(" + std::to_string(type_operand.value_or(0)) + ")";
    case Kind::Alignment:
        return "alignof(" + std::to_string(type_operand.value_or(0)) + ")";
    case Kind::TypeIdentity:
        return "type_identity(" + std::to_string(*argument_types[0]) + ","
            + std::to_string(*argument_types[1]) + ")";
    case Kind::Pack:
    case Kind::Application: {
        std::string result
            = (kind == Kind::Pack ? "pack(" : "application(") + std::to_string(parameter);
        for (std::size_t i = 0; i < argument_types.size(); ++i)
            result += argument_types[i] ? ",t" + std::to_string(*argument_types[i])
                                        : ",v" + elements[i]->canonical();
        return result + ")";
    }
    case Kind::Projection:
        return "project(" + left->canonical() + "," + variant_name
            + (right ? "," + right->canonical() : "") + ")";
    case Kind::Slice:
        return "slice(" + left->canonical() + "," + right->canonical()
            + (elements.empty() ? "" : "," + elements.front()->canonical()) + ")";
    case Kind::Deferred:
        return "query(" + std::to_string(parameter) + ")";
    case Kind::Invalid:
        return "invalid";
    case Kind::Unary:
        return "u(" + std::to_string(static_cast<int>(operation)) + "," + left->canonical() + ")"
            + suffix;
    case Kind::Binary:
        return "o(" + std::to_string(static_cast<int>(operation)) + "," + left->canonical() + ","
            + right->canonical() + ")" + suffix;
    }
    return "?";
}

std::string ConstantExpression::identity() const
{
    if (const auto value = evaluate(*this)) {
        if (const auto *integer = std::get_if<BigInt>(&*value))
            return "i(" + integer->decimal() + ")";
        return from_value(*value).canonical();
    }
    return canonical();
}

bool ConstantExpression::operator==(const ConstantExpression &other) const
{
    return identity() == other.identity();
}

ConstantExpression substitute_constant(
    const ConstantExpression &expression, const ConstantBindings &bindings)
{
    if (expression.kind == ConstantExpression::Kind::Deferred)
        return expression.left->kind == ConstantExpression::Kind::Invalid
            ? expression
            : substitute_constant(*expression.left, bindings);
    if (expression.kind == ConstantExpression::Kind::Parameter) {
        const auto found = bindings.find(expression.parameter);
        if (found == bindings.end())
            return expression;
        auto result = found->second;
        if (result.kind == ConstantExpression::Kind::Variable)
            result.string_type = expression.string_type;
        if (result.kind == ConstantExpression::Kind::Variable)
            result.integer_type = expression.integer_type;
        else if (expression.integer_type && result.integer_type != expression.integer_type) {
            result = ConstantExpression::unary(ScalarOperator::None, std::move(result));
            result.kind = ConstantExpression::Kind::Contextual;
            result.integer_type = expression.integer_type;
        }
        result.typed = expression.is_typed();
        if (expression.result_type)
            result.result_type = expression.result_type;
        return result;
    }
    auto result = expression;
    if (expression.left != nullptr)
        result.left = std::make_shared<const ConstantExpression>(
            substitute_constant(*expression.left, bindings));
    if (expression.right != nullptr)
        result.right = std::make_shared<const ConstantExpression>(
            substitute_constant(*expression.right, bindings));
    result.elements.clear();
    result.elements.reserve(expression.elements.size());
    for (const auto &element : expression.elements)
        result.elements.push_back(
            std::make_shared<const ConstantExpression>(substitute_constant(*element, bindings)));
    if (result.kind == ConstantExpression::Kind::Slice && result.left && result.right) {
        const auto &base = *result.left;
        if (base.kind == ConstantExpression::Kind::String
            || base.kind == ConstantExpression::Kind::Aggregate) {
            const auto length = base.kind == ConstantExpression::Kind::String
                ? base.bytes.size()
                : base.elements.size();
            const auto start = concrete_integer(*result.right);
            const auto end = result.elements.empty()
                ? std::optional<BigInt> { BigInt(static_cast<std::int64_t>(length)) }
                : concrete_integer(*result.elements.front());
            if (start && end) {
                const auto begin = start->to_uint64();
                const auto limit = end->to_uint64();
                if (!begin || !limit || *begin > *limit || *limit > length) {
                    result.kind = ConstantExpression::Kind::Invalid;
                    return result;
                }
                std::string bytes;
                if (base.kind == ConstantExpression::Kind::String)
                    bytes = base.bytes.substr(*begin, *limit - *begin);
                else {
                    bytes.reserve(*limit - *begin);
                    for (auto i = *begin; i < *limit; ++i) {
                        const auto byte = concrete_integer(*base.elements[i]);
                        const auto value = byte ? byte->to_unsigned_bounded(255) : std::nullopt;
                        if (!value)
                            return result;
                        bytes += static_cast<char>(*value);
                    }
                }
                auto folded = ConstantExpression::string_value(std::move(bytes));
                folded.typed = true;
                folded.result_type = result.result_type;
                return folded;
            }
        }
    }
    if (result.kind == ConstantExpression::Kind::Projection && result.left && !result.right
        && result.variant_name == "len" && result.left->kind == ConstantExpression::Kind::String) {
        auto length = ConstantExpression::integer_value(
            BigInt(static_cast<std::int64_t>(result.left->bytes.size())));
        length.integer_type = result.integer_type;
        length.result_type = result.result_type;
        length.typed = true;
        return length;
    }
    if (result.kind == ConstantExpression::Kind::Projection && result.left && result.right
        && result.left->kind == ConstantExpression::Kind::String) {
        if (const auto index = concrete_integer(*result.right)) {
            const auto offset = index->to_uint64();
            if (offset && *offset < result.left->bytes.size()) {
                auto byte = ConstantExpression::integer_value(
                    BigInt(static_cast<unsigned char>(result.left->bytes[*offset])));
                byte.integer_type = result.integer_type;
                byte.result_type = result.result_type;
                byte.typed = result.is_typed();
                return byte;
            }
            result.kind = ConstantExpression::Kind::Invalid;
        }
    }
    if (result.kind == ConstantExpression::Kind::Projection && result.left
        && result.left->kind == ConstantExpression::Kind::Aggregate) {
        const auto &base = *result.left;
        if (result.right) {
            if (const auto index = concrete_integer(*result.right)) {
                const auto offset = index->to_uint64();
                if (offset && *offset < base.elements.size())
                    return *base.elements[static_cast<std::size_t>(*offset)];
                result.kind = ConstantExpression::Kind::Invalid;
            }
        } else {
            for (std::size_t i = 0; i < base.member_names.size(); ++i)
                if (base.member_names[i] == result.variant_name)
                    return *base.elements[i];
            result.kind = ConstantExpression::Kind::Invalid;
        }
    }
    if (const auto value = evaluate(result); value.has_value()) {
        auto folded = ConstantExpression::from_value(*value);
        folded.integer_type = result.integer_type;
        folded.float_type = result.float_type;
        folded.typed = result.is_typed();
        folded.result_type = result.result_type;
        return folded;
    }
    return result;
}

std::optional<BigInt> concrete_integer(const ConstantExpression &expression)
{
    const auto value = evaluate(expression);
    if (value.has_value())
        if (const auto *integer = std::get_if<BigInt>(&*value))
            return *integer;
    return std::nullopt;
}

} // namespace ryo::compiler
