#include <ryo/compiler/hir_types.hpp>
#include <ryo/compiler/storage_layout.hpp>

#include <algorithm>
#include <unordered_set>

namespace ryo::compiler {

std::vector<std::string> HIRTypeTable::validate() const
{
    std::vector<std::string> errors;
    const auto reference = [&](TypeId id) {
        if (id >= records.size())
            errors.push_back("type table contains an invalid type reference");
    };
    for (std::size_t index = 0; index < records.size(); ++index) {
        const auto &type = records[index];
        if (type.id != index)
            errors.push_back("type identifiers must be dense and ordered");
        for (const auto &child : type.arguments)
            if (child.is_type())
                reference(child.type_id());
        for (const auto &parameter : type.parameters)
            if (parameter.constraint)
                reference(*parameter.constraint);
        for (const auto &field : type.fields)
            reference(field.type);
        for (const auto &variant : type.variants)
            if (variant.payload.has_value())
                reference(*variant.payload);
        if (type.underlying.has_value())
            reference(*type.underlying);
        for (const auto embedded : type.embedded_interfaces)
            reference(embedded);
        for (const auto &method : type.interface_methods) {
            for (const auto parameter : method.parameter_types)
                if (parameter >= records.size())
                    errors.push_back("type method has an unknown parameter type");
            if (method.return_type.has_value())
                reference(*method.return_type);
            if (method.variadic.size() != method.parameter_types.size())
                errors.push_back("type method has inconsistent parameter metadata");
        }
        const auto identities
            = (type.symbol != 0) + (type.effect_declaration != 0) + (type.parameter != 0);
        if (identities > 1 || (type.kind != HIRType::Kind::Named && identities != 0))
            errors.push_back("type has incompatible semantic identities");
        if ((type.kind == HIRType::Kind::Pointer || type.kind == HIRType::Kind::Slice)
            && (!type.name.empty() || type.arguments.size() != 1
                || !type.arguments.front().is_type()))
            errors.push_back("pointer and slice types require one child type ID");
        if (type.kind == HIRType::Kind::Array
            && (!type.name.empty() || type.arguments.size() != 1
                || !type.arguments.front().is_type() || !type.array_length.has_value()
                || (type.array_length->kind == ConstantExpression::Kind::Integer
                    && type.array_length->integer.is_negative())))
            errors.push_back("array types require one element type and a nonnegative length");
        if (type.kind == HIRType::Kind::Common
            && (type.arguments.size() < 2
                || std::ranges::any_of(type.arguments,
                    [](const GenericArgument &argument) { return !argument.is_type(); })))
            errors.push_back("common type requires at least two type operands");
        if ((type.kind == HIRType::Kind::Unit || type.kind == HIRType::Kind::Never
                || type.parameter != 0)
            && !type.arguments.empty())
            errors.push_back("type cannot have type arguments");
    }
    if (!errors.empty())
        return errors;
    // Nominal recursion goes through fields. Constructor arguments themselves
    // must remain finite so substitution and display can traverse them safely.
    std::vector<unsigned char> colors(records.size());
    const auto visit = [&](TypeId id, const auto &self) -> void {
        if (colors[id] == 2)
            return;
        if (colors[id] == 1) {
            errors.push_back("type constructor arguments form a cycle");
            return;
        }
        colors[id] = 1;
        for (const auto &child : records[id].arguments)
            if (child.is_type())
                self(child.type_id(), self);
        colors[id] = 2;
    };
    for (TypeId id = 0; id < records.size(); ++id)
        visit(id, visit);
    return errors;
}

TypeId HIRTypeTable::intern(HIRType type)
{
    if (type.kind == HIRType::Kind::Pointer && !type.name.empty()) {
        auto pointee = type;
        pointee.kind = HIRType::Kind::Named;
        HIRType pointer;
        pointer.kind = HIRType::Kind::Pointer;
        pointer.arguments.emplace_back(intern(std::move(pointee)));
        pointer.span = type.span;
        type = std::move(pointer);
    }
    if (type.kind == HIRType::Kind::Common && type.arguments.size() >= 2) {
        std::vector<TypeId> operands;
        const auto collect = [&](TypeId id, const auto &self) -> void {
            id = resolve_alias(id);
            if (records[id].kind == HIRType::Kind::Common)
                for (const auto &argument : records[id].arguments)
                    self(argument.type_id(), self);
            else if (records[id].kind != HIRType::Kind::Never)
                operands.push_back(id);
        };
        for (const auto &argument : type.arguments)
            collect(argument.type_id(), collect);
        if (operands.empty())
            return type.arguments.front().type_id();
        std::optional<ConstantIntegerType> integer;
        bool compatible = true;
        for (const auto operand : operands)
            if (const auto value = integer_type(operand)) {
                integer = integer ? ConstantIntegerType::common(*integer, *value) : value;
                if (!integer) {
                    compatible = false;
                    break;
                }
            }
        if (integer && compatible)
            for (const auto &candidate : records)
                if (integer_type(candidate.id) == integer) {
                    std::erase_if(
                        operands, [&](TypeId id) { return integer_type(id).has_value(); });
                    operands.push_back(candidate.id);
                    break;
                }
        std::ranges::sort(operands);
        operands.erase(std::unique(operands.begin(), operands.end()), operands.end());
        if (operands.size() == 1)
            return operands.front();
        type.arguments.clear();
        for (const auto operand : operands)
            type.arguments.emplace_back(operand);
    }
    const auto found = std::find_if(records.begin(), records.end(), [&](const HIRType &candidate) {
        return candidate.kind == type.kind && candidate.symbol == type.symbol
            && candidate.effect_declaration == type.effect_declaration
            && candidate.parameter == type.parameter && candidate.arguments == type.arguments
            && candidate.array_length == type.array_length
            && ((type.symbol != 0 || type.effect_declaration != 0 || type.parameter != 0)
                || candidate.name == type.name);
    });
    if (found != records.end())
        return found->id;
    const auto id = static_cast<TypeId>(records.size());
    HIRType record;
    record.kind = type.kind;
    record.name = std::move(type.name);
    record.arguments = std::move(type.arguments);
    record.span = type.span;
    record.symbol = type.symbol;
    record.effect_declaration = type.effect_declaration;
    record.parameter = type.parameter;
    record.array_length = std::move(type.array_length);
    record.id = id;
    records.push_back(std::move(record));
    return id;
}

std::optional<ConstantIntegerType> HIRTypeTable::integer_type(TypeId id) const
{
    id = resolve_alias(id);
    if (id >= records.size())
        return std::nullopt;
    const auto &type = records[id];
    if (type.kind != HIRType::Kind::Named || type.underlying || !type.layout
        || !type.layout->scalar_signed || type.layout->scalar_boolean)
        return std::nullopt;
    return ConstantIntegerType { type.layout->pointer_sized ? 64U : *type.layout->scalar_bits,
        *type.layout->scalar_signed, type.layout->pointer_sized };
}

bool HIRTypeTable::implicitly_convertible(TypeId source, TypeId target) const
{
    if (equivalent(source, target) || records[resolve_alias(source)].kind == HIRType::Kind::Never)
        return true;
    const auto from = integer_type(source);
    const auto to = integer_type(target);
    return from && to && from->converts_to(*to);
}

TypeId HIRTypeTable::common_type(TypeId left, TypeId right)
{
    HIRType type;
    type.kind = HIRType::Kind::Common;
    type.arguments = { GenericArgument { left }, GenericArgument { right } };
    return intern(std::move(type));
}

std::optional<TypeId> HIRTypeTable::common_type_failure(TypeId id) const
{
    std::unordered_set<TypeId> visited;
    const auto dependent = [&](TypeId type, const auto &self) -> bool {
        const auto &record = records[resolve_alias(type)];
        if (record.parameter || (record.array_length && record.array_length->dependent()))
            return true;
        return std::ranges::any_of(record.arguments, [&](const GenericArgument &argument) {
            return argument.is_type() ? self(argument.type_id(), self)
                                      : argument.constant().dependent();
        });
    };
    const auto visit = [&](TypeId type, const auto &self) -> std::optional<TypeId> {
        type = resolve_alias(type);
        if (!visited.insert(type).second)
            return std::nullopt;
        const auto &record = records[type];
        for (const auto &argument : record.arguments)
            if (argument.is_type())
                if (const auto failure = self(argument.type_id(), self))
                    return failure;
        if (record.kind == HIRType::Kind::Common && !dependent(type, dependent))
            return type;
        return std::nullopt;
    };
    return visit(id, visit);
}

std::string HIRTypeTable::common_type_error(TypeId id) const
{
    std::string message = "operands have no common type: ";
    for (const auto &argument : records[id].arguments) {
        if (message.back() != ' ')
            message += ", ";
        message += "`" + display(argument.type_id()) + "`";
    }
    return message;
}

TypeId HIRTypeTable::substitute(TypeId id, const GenericBindings &bindings)
{
    auto type = records.at(id);
    if (type.parameter != 0) {
        if (const auto found = bindings.types.find(type.parameter); found != bindings.types.end())
            return found->second;
    }
    for (auto &argument : type.arguments)
        argument = argument.is_type()
            ? GenericArgument(substitute(argument.type_id(), bindings))
            : GenericArgument(substitute_constant(argument.constant(), bindings));
    if (type.array_length.has_value())
        type.array_length = substitute_constant(*type.array_length, bindings);
    return intern(std::move(type));
}

TypeId HIRTypeTable::substitute(TypeId type, const std::vector<SymbolId> &parameters,
    const std::vector<GenericArgument> &arguments)
{
    GenericBindings bindings;
    for (std::size_t index = 0; index < std::min(parameters.size(), arguments.size()); ++index)
        bindings.bind(parameters[index], arguments[index]);
    return substitute(type, bindings);
}

HIRType HIRTypeTable::substitute(const HIRType &type, const std::vector<SymbolId> &parameters,
    const std::vector<GenericArgument> &arguments)
{
    return records[substitute(intern(type), parameters, arguments)];
}

HIRType HIRTypeTable::substitute(const HIRType &type, const GenericBindings &bindings)
{
    return records[substitute(intern(type), bindings)];
}

ConstantExpression HIRTypeTable::substitute_constant(
    const ConstantExpression &expression, const GenericBindings &bindings)
{
    auto result = expression;
    if (result.kind == ConstantExpression::Kind::Parameter)
        return ryo::compiler::substitute_constant(result, bindings.constants);
    if (result.type_operand) {
        result.type_operand = substitute(*result.type_operand, bindings);
        if (const auto layout = storage_layout(*this, *result.type_operand)) {
            const auto value
                = result.kind == ConstantExpression::Kind::Size ? layout->size : layout->alignment;
            result = ConstantExpression::integer_value(*BigInt::parse(std::to_string(value)));
            result.integer_type = ConstantIntegerType { 64, false, true };
        }
    }
    if (result.left)
        result.left = std::make_shared<const ConstantExpression>(
            substitute_constant(*result.left, bindings));
    if (result.right)
        result.right = std::make_shared<const ConstantExpression>(
            substitute_constant(*result.right, bindings));
    return ryo::compiler::substitute_constant(result, { });
}

void HIRTypeTable::complete_instances()
{
    for (TypeId id = 0; id < records.size(); ++id) {
        const auto type = records[id];
        if (type.kind == HIRType::Kind::Slice && type.fields.empty()) {
            const auto prototype
                = std::find_if(records.begin(), records.end(), [](const HIRType &candidate) {
                      return candidate.kind == HIRType::Kind::Slice && candidate.fields.size() == 2;
                  });
            if (prototype != records.end()) {
                auto fields = prototype->fields;
                HIRType pointer;
                pointer.kind = HIRType::Kind::Pointer;
                pointer.arguments = type.arguments;
                pointer.span = type.span;
                fields.front().type = intern(std::move(pointer));
                records[id].fields = std::move(fields);
            }
        }
        if (type.kind != HIRType::Kind::Named || type.arguments.empty() || type.symbol == 0)
            continue;
        const auto definition
            = std::find_if(records.begin(), records.end(), [&](const HIRType &candidate) {
                  return candidate.kind == HIRType::Kind::Named && candidate.symbol == type.symbol
                      && candidate.arguments.empty()
                      && candidate.parameters.size() == type.arguments.size();
              });
        if (definition == records.end())
            continue;
        const auto &source = *definition;
        GenericBindings bindings;
        for (std::size_t index = 0; index < source.parameters.size(); ++index)
            bindings.bind(source.parameters[index].symbol, type.arguments[index]);
        auto instance = source;
        instance.id = id;
        instance.arguments = type.arguments;
        instance.span = type.span;
        for (auto &parameter : instance.parameters)
            if (parameter.constraint)
                parameter.constraint = substitute(*parameter.constraint, bindings);
        for (auto &field : instance.fields)
            field.type = substitute(field.type, bindings);
        for (auto &variant : instance.variants)
            if (variant.payload.has_value())
                variant.payload = substitute(*variant.payload, bindings);
        for (auto &method : instance.interface_methods) {
            for (auto &parameter : method.parameter_types)
                parameter = substitute(parameter, bindings);
            if (method.return_type.has_value())
                method.return_type = substitute(*method.return_type, bindings);
        }
        for (auto &interface : instance.embedded_interfaces)
            interface = substitute(interface, bindings);
        if (instance.underlying.has_value())
            instance.underlying = substitute(*instance.underlying, bindings);
        records[id] = std::move(instance);
    }
}

TypeId HIRTypeTable::resolve_alias(TypeId id) const
{
    std::unordered_set<TypeId> seen;
    while (id < records.size() && records[id].declaration_kind == TypeDecl::Kind::Alias
        && records[id].underlying.has_value() && seen.insert(id).second)
        id = *records[id].underlying;
    return id;
}

bool HIRTypeTable::equivalent(TypeId left, TypeId right) const
{
    left = resolve_alias(left);
    right = resolve_alias(right);
    if (left >= records.size() || right >= records.size())
        return false;
    if (left == right)
        return true;
    const auto &a = records[left];
    const auto &b = records[right];
    if (a.kind != b.kind || a.symbol != b.symbol || a.parameter != b.parameter
        || a.effect_declaration != b.effect_declaration || a.arguments.size() != b.arguments.size()
        || a.array_length != b.array_length)
        return false;
    if (a.symbol == 0 && a.parameter == 0 && a.effect_declaration == 0 && a.name != b.name)
        return false;
    for (std::size_t index = 0; index < a.arguments.size(); ++index)
        if (a.arguments[index].is_type() != b.arguments[index].is_type()
            || (a.arguments[index].is_type()
                    ? !equivalent(a.arguments[index].type_id(), b.arguments[index].type_id())
                    : a.arguments[index].constant() != b.arguments[index].constant()))
            return false;
    return true;
}

std::string HIRTypeTable::display(TypeId id) const
{
    if (id >= records.size())
        return "<unknown>";
    const auto &type = records[id];
    switch (type.kind) {
    case HIRType::Kind::Common: {
        std::string result = "Common(";
        for (const auto &argument : type.arguments) {
            if (result.size() > 7)
                result += ", ";
            result += display(argument.type_id());
        }
        return result + ")";
    }
    case HIRType::Kind::Unit:
        return "()";
    case HIRType::Kind::Never:
        return "Never";
    case HIRType::Kind::Pointer:
        return type.arguments.size() == 1 ? "*" + display(type.arguments.front().type_id())
                                          : "*<?>";
    case HIRType::Kind::Slice:
        return type.arguments.size() == 1 ? "[]" + display(type.arguments.front().type_id())
                                          : "[]<?>";
    case HIRType::Kind::Array:
        return type.arguments.size() == 1 && type.array_length.has_value() ? "["
                + (concrete_integer(*type.array_length).has_value()
                        ? concrete_integer(*type.array_length)->decimal()
                        : type.array_length->canonical())
                + "]" + display(type.arguments.front().type_id())
                                                                           : "[<?>]<?>";
    case HIRType::Kind::Named:
        break;
    }
    auto result = type.name;
    if (!type.arguments.empty()) {
        result += '[';
        for (std::size_t index = 0; index < type.arguments.size(); ++index) {
            if (index != 0)
                result += ", ";
            result += type.arguments[index].is_type()
                ? display(type.arguments[index].type_id())
                : type.arguments[index].constant().canonical();
        }
        result += ']';
    }
    return result;
}

} // namespace ryo::compiler
