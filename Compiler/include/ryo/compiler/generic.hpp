#pragma once

#include <cstdint>
#include <optional>
#include <unordered_map>
#include <variant>

#include <ryo/compiler/constant_expression.hpp>

namespace ryo::compiler {

using TypeId = std::uint32_t;
using DeclarationId = std::uint32_t;
using SymbolId = std::uint32_t;

struct GenericArgument {
    std::variant<TypeId, ConstantExpression, std::vector<GenericArgument>> value;

    explicit GenericArgument(TypeId type)
        : value(type)
    {
    }
    explicit GenericArgument(ConstantExpression constant)
        : value(std::move(constant))
    {
    }
    explicit GenericArgument(std::vector<GenericArgument> elements)
        : value(std::move(elements))
    {
    }
    [[nodiscard]] bool is_pack() const
    {
        return std::holds_alternative<std::vector<GenericArgument>>(value);
    }
    [[nodiscard]] const std::vector<GenericArgument> &pack() const
    {
        return std::get<std::vector<GenericArgument>>(value);
    }
    [[nodiscard]] bool is_type() const { return std::holds_alternative<TypeId>(value); }
    [[nodiscard]] TypeId type_id() const { return std::get<TypeId>(value); }
    [[nodiscard]] const ConstantExpression &constant() const
    {
        return std::get<ConstantExpression>(value);
    }
    [[nodiscard]] ConstantExpression encode() const
    {
        if (!is_pack())
            return constant();
        ConstantExpression result;
        result.kind = ConstantExpression::Kind::Pack;
        for (const auto &element : pack()) {
            result.argument_types.emplace_back(
                element.is_type() ? std::optional<TypeId> { element.type_id() } : std::nullopt);
            result.elements.emplace_back(std::make_shared<const ConstantExpression>(
                element.is_type() ? ConstantExpression { } : element.encode()));
        }
        return result;
    }
    static GenericArgument decode(const ConstantExpression &value)
    {
        if (value.kind != ConstantExpression::Kind::Pack)
            return GenericArgument { value };
        std::vector<GenericArgument> elements;
        elements.reserve(value.elements.size());
        for (std::size_t index = 0; index < value.elements.size(); ++index)
            elements.emplace_back(value.argument_types[index]
                    ? GenericArgument { *value.argument_types[index] }
                    : decode(*value.elements[index]));
        return GenericArgument { std::move(elements) };
    }
    bool operator==(const GenericArgument &) const = default;
};

struct GenericParameter {
    enum class Kind { Type, Integer, Boolean, String } kind = Kind::Type;
    SymbolId symbol = 0;
    std::optional<TypeId> constant_type = std::nullopt;
    bool variadic = false;
    bool implicit = false;
};

struct GenericBindings {
    std::unordered_map<SymbolId, TypeId> types;
    ConstantBindings constants;
    std::unordered_map<SymbolId, std::vector<GenericArgument>> packs;

    void bind(SymbolId parameter, const GenericArgument &argument)
    {
        if (argument.is_pack())
            packs.insert_or_assign(parameter, argument.pack());
        else if (argument.is_type())
            types.insert_or_assign(parameter, argument.type_id());
        else
            constants.insert_or_assign(parameter, argument.constant());
    }
};

} // namespace ryo::compiler
