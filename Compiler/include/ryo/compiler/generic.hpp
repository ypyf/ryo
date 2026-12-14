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
    std::variant<TypeId, ConstantExpression> value;

    explicit GenericArgument(TypeId type)
        : value(type)
    {
    }
    explicit GenericArgument(ConstantExpression constant)
        : value(std::move(constant))
    {
    }
    [[nodiscard]] bool is_type() const { return std::holds_alternative<TypeId>(value); }
    [[nodiscard]] TypeId type_id() const { return std::get<TypeId>(value); }
    [[nodiscard]] const ConstantExpression &constant() const
    {
        return std::get<ConstantExpression>(value);
    }
    bool operator==(const GenericArgument &) const = default;
};

struct GenericParameter {
    enum class Kind { Type, Integer, Boolean, String } kind = Kind::Type;
    SymbolId symbol = 0;
    std::optional<TypeId> constraint;
    bool variadic = false;
    bool implicit = false;
};

struct GenericBindings {
    std::unordered_map<SymbolId, TypeId> types;
    ConstantBindings constants;

    void bind(SymbolId parameter, const GenericArgument &argument)
    {
        if (argument.is_type())
            types.insert_or_assign(parameter, argument.type_id());
        else
            constants.insert_or_assign(parameter, argument.constant());
    }
};

} // namespace ryo::compiler
