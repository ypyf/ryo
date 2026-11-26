#include <ryo/compiler/hir_types.hpp>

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
        for (const auto child : type.arguments)
            reference(child);
        for (const auto &constraint : type.parameter_constraints)
            if (constraint.has_value())
                reference(*constraint);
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
            && (!type.name.empty() || type.arguments.size() != 1))
            errors.push_back("pointer and slice types require one child type ID");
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
        for (const auto child : records[id].arguments)
            self(child, self);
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
        type = HIRType { HIRType::Kind::Pointer, { }, { intern(std::move(pointee)) }, type.span };
    }
    const auto found = std::find_if(records.begin(), records.end(), [&](const HIRType &candidate) {
        return candidate.kind == type.kind && candidate.symbol == type.symbol
            && candidate.effect_declaration == type.effect_declaration
            && candidate.parameter == type.parameter && candidate.arguments == type.arguments
            && ((type.symbol != 0 || type.effect_declaration != 0 || type.parameter != 0)
                || candidate.name == type.name);
    });
    if (found != records.end())
        return found->id;
    const auto id = static_cast<TypeId>(records.size());
    HIRType record { type.kind, std::move(type.name), std::move(type.arguments), type.span };
    record.symbol = type.symbol;
    record.effect_declaration = type.effect_declaration;
    record.parameter = type.parameter;
    record.id = id;
    records.push_back(std::move(record));
    return id;
}

TypeId HIRTypeTable::substitute(TypeId id, const std::unordered_map<SymbolId, TypeId> &bindings)
{
    auto type = records.at(id);
    if (type.parameter != 0) {
        if (const auto found = bindings.find(type.parameter); found != bindings.end())
            return found->second;
    }
    for (auto &argument : type.arguments)
        argument = substitute(argument, bindings);
    return intern(std::move(type));
}

TypeId HIRTypeTable::substitute(
    TypeId type, const std::vector<SymbolId> &parameters, const std::vector<TypeId> &arguments)
{
    std::unordered_map<SymbolId, TypeId> bindings;
    for (std::size_t index = 0; index < std::min(parameters.size(), arguments.size()); ++index)
        bindings.emplace(parameters[index], arguments[index]);
    return substitute(type, bindings);
}

HIRType HIRTypeTable::substitute(const HIRType &type, const std::vector<SymbolId> &parameters,
    const std::vector<TypeId> &arguments)
{
    return records[substitute(intern(type), parameters, arguments)];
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
                fields.front().type
                    = intern(HIRType { HIRType::Kind::Pointer, { }, type.arguments, type.span });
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
        auto source = *definition;
        std::unordered_map<SymbolId, TypeId> bindings;
        for (std::size_t index = 0; index < source.parameters.size(); ++index)
            bindings.emplace(source.parameters[index], type.arguments[index]);
        auto instance = source;
        instance.id = id;
        instance.arguments = type.arguments;
        instance.span = type.span;
        for (auto &constraint : instance.parameter_constraints)
            if (constraint.has_value())
                constraint = substitute(*constraint, bindings);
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
        || a.effect_declaration != b.effect_declaration || a.arguments.size() != b.arguments.size())
        return false;
    if (a.symbol == 0 && a.parameter == 0 && a.effect_declaration == 0 && a.name != b.name)
        return false;
    for (std::size_t index = 0; index < a.arguments.size(); ++index)
        if (!equivalent(a.arguments[index], b.arguments[index]))
            return false;
    return true;
}

std::string HIRTypeTable::display(TypeId id) const
{
    if (id >= records.size())
        return "<unknown>";
    const auto &type = records[id];
    switch (type.kind) {
    case HIRType::Kind::Unit:
        return "()";
    case HIRType::Kind::Never:
        return "Never";
    case HIRType::Kind::Pointer:
        return type.arguments.size() == 1 ? "*" + display(type.arguments.front()) : "*<?>";
    case HIRType::Kind::Slice:
        return type.arguments.size() == 1 ? "[]" + display(type.arguments.front()) : "[]<?>";
    case HIRType::Kind::Named:
        break;
    }
    auto result = type.name;
    if (!type.arguments.empty()) {
        result += '[';
        for (std::size_t index = 0; index < type.arguments.size(); ++index) {
            if (index != 0)
                result += ", ";
            result += display(type.arguments[index]);
        }
        result += ']';
    }
    return result;
}

} // namespace ryo::compiler
