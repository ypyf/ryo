#include <ryo/compiler/hir.hpp>
#include <ryo/compiler/storage_layout.hpp>

#include <algorithm>
#include <cassert>
#include <unordered_map>
#include <unordered_set>

namespace ryo::compiler {

std::vector<std::string> HIRTypeTable::validate() const
{
    std::vector<std::string> errors;
    const auto reference = [&](TypeId id) {
        if (id >= records.size())
            errors.emplace_back("type table contains an invalid type reference");
    };
    for (std::size_t index = 0; index < records.size(); ++index) {
        const auto &type = records[index];
        if (type.id != index)
            errors.emplace_back("type identifiers must be dense and ordered");
        if (type.read_only && type.kind != HIRType::Kind::Pointer
            && type.kind != HIRType::Kind::Slice)
            errors.emplace_back("only pointers and slices carry access qualification");
        for (const auto &child : type.arguments)
            if (child.is_type())
                reference(child.type_id());
        if (type.kind != HIRType::Kind::Named && !type.fields.empty())
            errors.emplace_back("only named types can declare fields");
        if (type.kind == HIRType::Kind::Tuple
            && std::ranges::any_of(
                type.arguments, [](const auto &argument) { return !argument.is_type(); }))
            errors.emplace_back("tuple components must be types");
        if ((type.kind == HIRType::Kind::CFunction || type.kind == HIRType::Kind::Function)
            && (type.arguments.empty() || (type.c_variadic && type.arguments.size() < 2)
                || std::ranges::any_of(
                    type.arguments, [](const auto &argument) { return !argument.is_type(); })))
            errors.emplace_back("C function type requires a result and valid parameter types");
        if (type.tuple_pack
            && (type.kind != HIRType::Kind::Tuple || type.arguments.empty()
                || !type.arguments.back().is_type()
                || type.arguments.back().type_id() >= records.size()
                || !records[type.arguments.back().type_id()].parameter))
            errors.emplace_back("tuple expansion requires a trailing type parameter");
        if (type.c_variadic && type.kind != HIRType::Kind::CFunction)
            errors.emplace_back("only C function types carry C variadic metadata");
        for (auto bound : type.constraints.interfaces()) {
            reference(bound.subject);
            reference(bound.interface);
        }
        for (const auto &parameter : type.parameters)
            if (parameter.constant_type)
                reference(*parameter.constant_type);
        for (const auto &field : type.fields)
            reference(field.type);
        for (const auto &variant : type.variants)
            if (variant.payload.has_value())
                reference(*variant.payload);
        if (type.underlying.has_value())
            reference(*type.underlying);
        if (type.enum_underlying.has_value())
            reference(*type.enum_underlying);
        for (const auto embedded : type.embedded_interfaces)
            reference(embedded);
        for (const auto &method : type.interface_methods) {
            for (auto bound : method.constraints.interfaces()) {
                reference(bound.subject);
                reference(bound.interface);
            }
            for (const auto &parameter : method.generic_parameters)
                if (parameter.constant_type)
                    reference(*parameter.constant_type);
            for (const auto parameter : method.parameter_types)
                if (parameter >= records.size())
                    errors.emplace_back("type method has an unknown parameter type");
            if (method.return_type.has_value())
                reference(*method.return_type);
            for (const auto effect : method.uses_bounds)
                reference(effect);
            if (method.variadic.size() != method.parameter_types.size())
                errors.emplace_back("type method has inconsistent parameter metadata");
        }
        const auto identities
            = (type.symbol != 0) + (type.effect_declaration != 0) + (type.parameter != 0);
        if (identities > 1 || (type.kind != HIRType::Kind::Named && identities != 0))
            errors.emplace_back("type has incompatible semantic identities");
        if ((type.kind == HIRType::Kind::Pointer || type.kind == HIRType::Kind::Slice)
            && (!type.name.empty() || type.arguments.size() != 1
                || !type.arguments.front().is_type()))
            errors.emplace_back("pointer and slice types require one child type ID");
        if (type.kind == HIRType::Kind::Array
            && (!type.name.empty() || type.arguments.size() != 1
                || !type.arguments.front().is_type() || !type.array_length.has_value()
                || (type.array_length->kind == ConstantExpression::Kind::Integer
                    && type.array_length->integer.is_negative())))
            errors.emplace_back("array types require one element type and a nonnegative length");
        if (type.kind == HIRType::Kind::Common
            && (type.arguments.size() != 2
                || std::ranges::any_of(type.arguments,
                    [](const GenericArgument &argument) { return !argument.is_type(); })))
            errors.emplace_back("common type requires exactly two type operands");
        if ((type.kind == HIRType::Kind::Never || type.kind == HIRType::Kind::Void
                || type.parameter != 0)
            && !type.arguments.empty())
            errors.emplace_back("type cannot have type arguments");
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
            errors.emplace_back("type constructor arguments form a cycle");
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

TypeId HIRTypeTable::intern(const HIRType &type)
{
    if (type.kind == HIRType::Kind::Inference) {
        const auto id = static_cast<TypeId>(records.size());
        records.push_back(type);
        records.back().id = id;
        return id;
    }
    // Copies may have been edited or imported from another table. Reuse an
    // ID only after checking its local constructor, including child IDs.
    if (type.id < records.size()) {
        const auto &known = records[type.id];
        if (&known == &type
            || (compatible_shape(type, known) && !type.array_length
                && std::ranges::equal(type.arguments, known.arguments,
                    [](const GenericArgument &a, const GenericArgument &b) {
                        return a.is_type() && b.is_type() && a.type_id() == b.type_id();
                    })))
            return type.id;
    }
    std::vector<std::variant<TypeId, std::string>> arguments;
    arguments.reserve(type.arguments.size());
    for (const auto &argument : type.arguments) {
        if (argument.is_type())
            arguments.emplace_back(argument.type_id());
        else
            arguments.emplace_back(argument.encode().identity());
    }
    // Remapping between tables can reverse the local IDs of an unordered pair.
    const bool swap_arguments = type.kind == HIRType::Kind::Common && type.arguments.size() == 2
        && type.arguments[0].is_type() && type.arguments[1].is_type()
        && type.arguments[0].type_id() > type.arguments[1].type_id();
    if (swap_arguments)
        std::swap(arguments[0], arguments[1]);
    auto effects = type.function_effects;
    std::ranges::sort(effects);
    effects.erase(std::ranges::unique(effects).begin(), effects.end());
    NodeKey key { type.kind, type.symbol, type.effect_declaration, type.parameter, type.effect_kind,
        type.symbol || type.effect_declaration || type.parameter ? std::string { } : type.name,
        std::move(arguments),
        type.array_length ? std::optional { type.array_length->identity() } : std::nullopt,
        type.read_only, type.c_variadic, type.tuple_pack, effects };
    if (const auto found = nodes_.find(key); found != nodes_.end())
        return found->second;
    const auto id = static_cast<TypeId>(records.size());
    auto &record = records.emplace_back();
    record.kind = type.kind;
    record.c_variadic = type.c_variadic;
    record.tuple_pack = type.tuple_pack;
    record.function_effects = std::move(effects);
    record.read_only = type.read_only;
    record.name = type.name;
    record.arguments = type.arguments;
    if (swap_arguments)
        std::swap(record.arguments[0], record.arguments[1]);
    record.span = type.span;
    record.symbol = type.symbol;
    record.effect_declaration = type.effect_declaration;
    record.effect_kind = type.effect_kind;
    record.parameter = type.parameter;
    record.array_length = type.array_length;
    record.id = id;
    nodes_.emplace(std::move(key), id);
    if (records[id].kind == HIRType::Kind::Named && records[id].symbol
        && !records[id].arguments.empty()) {
        instances_.push_back(id);
        instance_states_.emplace(id, InstanceState { });
    }
    return id;
}

TypeId HIRTypeTable::define(HIRType type)
{
    assert(type.kind == HIRType::Kind::Named && type.symbol && type.arguments.empty());
    const auto id = intern(type);
    type.id = id;
    definitions_.insert_or_assign(type.symbol, id);
    records[id] = std::move(type);
    ++definition_revision_;
    next_instance_ = 0;
    return id;
}

std::optional<unsigned> HIRTypeTable::float_type(TypeId id) const
{
    const auto &type = records[resolve_alias(id)];
    return type.kind == HIRType::Kind::Named && !type.underlying && type.layout
            && type.layout->scalar_floating
        ? type.layout->scalar_bits
        : std::nullopt;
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
    const auto &a = records[resolve_alias(source)];
    const auto &b = records[resolve_alias(target)];
    if (a.kind == HIRType::Kind::Function && b.kind == HIRType::Kind::Function
        && a.arguments == b.arguments)
        return compatible_shape(a, b, true);
    if ((a.kind == HIRType::Kind::Pointer || a.kind == HIRType::Kind::Slice) && a.kind == b.kind
        && (!a.read_only || b.read_only)) {
        if (a.kind == HIRType::Kind::Pointer) {
            const auto &target_element = records[resolve_alias(b.arguments.front().type_id())];
            if (target_element.kind == HIRType::Kind::Void)
                return true;
        }
        return equivalent(a.arguments.front().type_id(), b.arguments.front().type_id());
    }
    if (a.kind == HIRType::Kind::Pointer && b.kind == HIRType::Kind::Slice
        && (!a.read_only || b.read_only)) {
        const auto &array = records[resolve_alias(a.arguments.front().type_id())];
        return array.kind == HIRType::Kind::Array
            && equivalent(array.arguments.front().type_id(), b.arguments.front().type_id());
    }
    if (const auto a = float_type(source), b = float_type(target); a && b)
        return *a <= *b;
    const auto from = integer_type(source);
    const auto to = integer_type(target);
    return from && to && from->converts_to(*to);
}

TypeId HIRTypeTable::pointer_type(TypeId element, bool read_only)
{
    HIRType type;
    type.kind = HIRType::Kind::Pointer;
    type.arguments.emplace_back(element);
    type.read_only = read_only;
    return intern(type);
}

TypeId HIRTypeTable::slice_type(TypeId element, bool read_only)
{
    HIRType type;
    type.kind = HIRType::Kind::Slice;
    type.arguments.emplace_back(element);
    type.read_only = read_only;
    return intern(type);
}

bool HIRTypeTable::is_byte_slice(TypeId id) const
{
    const auto &type = records[resolve_alias(id)];
    if (type.kind != HIRType::Kind::Slice || !type.read_only || type.arguments.size() != 1)
        return false;
    const auto byte = integer_type(type.arguments.front().type_id());
    return byte && byte->bits == 8 && !byte->is_signed && !byte->pointer_sized;
}

bool HIRTypeTable::is_byte_array(TypeId id) const
{
    const auto &type = records[resolve_alias(id)];
    if (type.kind != HIRType::Kind::Array || !type.array_length || type.arguments.size() != 1)
        return false;
    const auto byte = integer_type(type.arguments.front().type_id());
    return byte && byte->bits == 8 && !byte->is_signed && !byte->pointer_sized;
}

TypeComputationResult TypeNormalizer::common(TypeId left, TypeId right)
{
    return TypeAnalysis(types_).inspect(common_node(left, right)).computation;
}

TypeId TypeNormalizer::rebuild(const HIRType &type)
{
    if (type.kind == HIRType::Kind::Common)
        return common_node(type.arguments.at(0).type_id(), type.arguments.at(1).type_id());
    return types_.intern(type);
}

TypeId TypeNormalizer::common_node(TypeId left, TypeId right)
{
    left = types_.resolve_alias(left);
    right = types_.resolve_alias(right);
    if (left == right || types_.records[right].kind == HIRType::Kind::Never)
        return left;
    if (types_.records[left].kind == HIRType::Kind::Never)
        return right;
    if (const auto a = types_.float_type(left), b = types_.float_type(right); a && b)
        return *a >= *b ? left : right;
    const auto a = types_.integer_type(left);
    const auto b = types_.integer_type(right);
    if (a && b)
        if (const auto common = ConstantIntegerType::common(*a, *b))
            for (const auto &candidate : types_.records)
                if (types_.integer_type(candidate.id) == common)
                    return types_.resolve_alias(candidate.id);
    const auto &x = types_.records[left];
    const auto &y = types_.records[right];
    if (x.kind == HIRType::Kind::Pointer && y.kind == HIRType::Kind::Pointer
        && types_.equivalent(x.arguments[0].type_id(), y.arguments[0].type_id()))
        return types_.pointer_type(x.arguments[0].type_id(), x.read_only || y.read_only);
    // Absorption preserves both type identity and undefined computations.
    // Rejoining either original operand cannot change a successful result.
    const auto absorbs = [&](TypeId computation, TypeId operand) {
        const auto &node = types_.records[computation];
        return node.kind == HIRType::Kind::Common
            && (node.arguments[0].type_id() == operand || node.arguments[1].type_id() == operand);
    };
    if (absorbs(left, right))
        return left;
    if (absorbs(right, left))
        return right;
    HIRType type;
    type.kind = HIRType::Kind::Common;
    type.arguments = { GenericArgument { left }, GenericArgument { right } };
    return types_.intern(type);
}

namespace {
void merge_properties(TypeProperties &result, const TypeProperties &child)
{
    const auto id = type_term(result.computation);
    result.pending_common |= child.pending_common;
    result.rigid |= child.rigid;
    result.inference |= child.inference;
    result.dependent |= child.dependent;
    if (std::holds_alternative<FailedType>(result.computation))
        return;
    if (const auto *failure = std::get_if<FailedType>(&child.computation))
        result.computation = FailedType { id, failure->cause };
    else if (std::holds_alternative<UnresolvedType>(child.computation))
        result.computation = UnresolvedType { id };
}
}

TypeProperties TypeAnalysis::inspect(const ConstantExpression &expression)
{
    TypeProperties result { };
    const auto merge = [&](const TypeProperties &child) { merge_properties(result, child); };
    const auto constant = [&](const ConstantExpression &value, const auto &self) -> void {
        result.inference |= value.kind == ConstantExpression::Kind::Variable;
        result.rigid |= value.kind == ConstantExpression::Kind::Parameter;
        if (value.kind == ConstantExpression::Kind::Aggregate)
            merge(inspect(value.aggregate_type));
        result.dependent |= value.dependent();
        if (value.type_operand)
            merge(inspect(*value.type_operand));
        if (value.result_type)
            merge(inspect(*value.result_type));
        for (const auto &argument : value.argument_types)
            if (argument)
                merge(inspect(*argument));
        for (const auto &element : value.elements)
            if (element)
                self(*element, self);
        if (value.left)
            self(*value.left, self);
        if (value.right)
            self(*value.right, self);
    };
    constant(expression, constant);
    return result;
}

const TypeProperties &TypeAnalysis::inspect(TypeId id)
{
    id = types_.resolve_alias(id);
    const auto [entry, inserted] = results_.try_emplace(id);
    if (!inserted)
        return entry->second;
    auto &result = entry->second;
    const auto &type = types_.records.at(id);
    result.computation = ResolvedType { id };
    result.inference = type.kind == HIRType::Kind::Inference;
    result.rigid = type.parameter != 0;
    result.dependent = result.inference || type.parameter != 0;
    const auto merge = [&](const TypeProperties &child) { merge_properties(result, child); };
    for (auto effect : type.function_effects)
        merge(inspect(effect));
    for (const auto &argument : type.arguments) {
        if (argument.is_type())
            merge(inspect(argument.type_id()));
        else
            merge(inspect(argument.encode()));
    }
    if (type.array_length)
        merge(inspect(*type.array_length));
    if (type.kind == HIRType::Kind::Common && result.inference)
        result.pending_common = true;
    if (type.kind == HIRType::Kind::Common
        && !std::holds_alternative<FailedType>(result.computation))
        result.computation = result.dependent ? TypeComputationResult { UnresolvedType { id } }
                                              : TypeComputationResult { FailedType { id, id } };
    return result;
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

// Preserve the identity of inputs returned by a successful probe, even when
// their definitions contain references outside the matched type pattern.
TypeImport TypeImport::reverse(HIRTypeTable &original) const
{
    assert(&original == &source_);
    TypeImport result(target_, original);
    for (const auto &[source, target] : results_)
        result.results_.emplace(target, source);
    return result;
}

ConstantExpression TypeImport::constant(ConstantExpression value)
{
    if (&source_ == &target_)
        return value;
    imported_inference_ |= value.kind == ConstantExpression::Kind::Variable;
    if (value.type_operand)
        value.type_operand = apply(*value.type_operand);
    if (value.result_type)
        value.result_type = apply(*value.result_type);
    for (auto &argument : value.argument_types)
        if (argument)
            argument = apply(*argument);
    if (value.kind == ConstantExpression::Kind::Aggregate)
        value.aggregate_type = apply(value.aggregate_type);
    if (value.left)
        value.left = std::make_shared<const ConstantExpression>(constant(*value.left));
    if (value.right)
        value.right = std::make_shared<const ConstantExpression>(constant(*value.right));
    for (auto &element : value.elements)
        element = std::make_shared<const ConstantExpression>(constant(*element));
    return value;
}

TypeId TypeImport::apply(TypeId source)
{
    if (&source_ == &target_)
        return source;
    if (const auto found = results_.find(source); found != results_.end())
        return found->second;
    auto record = source_.records.at(source);
    imported_inference_ |= record.kind == HIRType::Kind::Inference;
    for (auto &effect : record.function_effects)
        effect = apply(effect);
    for (auto &argument : record.arguments)
        argument = argument.is_type() ? GenericArgument { apply(argument.type_id()) }
                                      : GenericArgument::decode(constant(argument.encode()));
    if (record.array_length)
        record.array_length = constant(*record.array_length);
    const auto id = target_.intern(record);
    results_.emplace(source, id);
    target_.complete_instance(id);
    if (target_.records[id].definition_complete || record.kind == HIRType::Kind::Common)
        return id;
    record.id = id;
    if (record.declared_alignment_expression)
        record.declared_alignment_expression = std::make_shared<const ConstantExpression>(
            constant(*record.declared_alignment_expression));
    for (auto &field : record.fields)
        if (field.declared_alignment_expression)
            field.declared_alignment_expression = std::make_shared<const ConstantExpression>(
                constant(*field.declared_alignment_expression));
    const auto parameter = [&](GenericParameter &value) {
        if (value.constant_type)
            value.constant_type = apply(*value.constant_type);
    };
    record.constraints.transform(
        target_, [&](TypeId t) { return apply(t); }, [&](const auto &v) { return constant(v); });
    for (auto &value : record.parameters)
        parameter(value);
    for (auto &field : record.fields)
        field.type = apply(field.type);
    for (auto &variant : record.variants)
        if (variant.payload)
            variant.payload = apply(*variant.payload);
    for (auto &method : record.interface_methods) {
        method.constraints.transform(
            target_, [&](TypeId t) { return apply(t); },
            [&](const auto &v) { return constant(v); });
        for (auto &value : method.generic_parameters)
            parameter(value);
        for (auto &value : method.parameter_types)
            value = apply(value);
        if (method.return_type)
            method.return_type = apply(*method.return_type);
        for (auto &effect : method.uses_bounds)
            effect = apply(effect);
    }
    for (auto &interface : record.embedded_interfaces)
        interface = apply(interface);
    if (record.underlying)
        record.underlying = apply(*record.underlying);
    if (record.enum_underlying)
        record.enum_underlying = apply(*record.enum_underlying);
    if (record.kind == HIRType::Kind::Named && record.symbol && record.arguments.empty())
        target_.define(std::move(record));
    else
        target_.records[id] = std::move(record);
    return id;
}

TypeSubstitution::TypeSubstitution(HIRTypeTable &types, const std::vector<SymbolId> &parameters,
    const std::vector<GenericArgument> &arguments)
    : types_(types)
{
    for (std::size_t index = 0; index < std::min(parameters.size(), arguments.size()); ++index)
        bindings_.bind(parameters[index], arguments[index]);
}

TypeId TypeSubstitution::apply(TypeId source)
{
    if (const auto found = results_.find(source); found != results_.end())
        return found->second;
    const auto &original = types_.records.at(source);
    if (original.kind == HIRType::Kind::Inference)
        return source;
    if (original.parameter != 0) {
        if (std::ranges::find(replaced_parameters_, original.parameter)
            != replaced_parameters_.end()) {
            types_.complete_instance(replacement_type_);
            results_.emplace(source, replacement_type_);
            return replacement_type_;
        }
        if (const auto found = bindings_.types.find(original.parameter);
            found != bindings_.types.end()) {
            types_.complete_instance(found->second);
            results_.emplace(source, found->second);
            return found->second;
        }
    }
    // Leaf constructors cannot contain substitutions. Nominal fields and
    // their alignment expressions are specialized by complete_instance.
    if (original.arguments.empty() && original.function_effects.empty() && !original.array_length)
        return source;
    auto type = original;
    for (auto &effect : type.function_effects)
        effect = apply(effect);
    const auto fixed = type.arguments.size() - type.tuple_pack;
    for (std::size_t i = 0; i < fixed; ++i)
        type.arguments[i] = argument(type.arguments[i]);
    if (type.tuple_pack) {
        const auto symbol = types_.records[type.arguments.back().type_id()].parameter;
        if (const auto pack = bindings_.packs.find(symbol); pack != bindings_.packs.end()) {
            type.arguments.pop_back();
            type.arguments.insert(type.arguments.end(), pack->second.begin(), pack->second.end());
            type.tuple_pack = false;
        }
    }
    if (type.array_length)
        type.array_length = constant(*type.array_length);
    const auto result = TypeNormalizer(types_).rebuild(type);
    types_.complete_instance(result);
    results_.emplace(source, result);
    return result;
}

HIRType TypeSubstitution::apply(const HIRType &type)
{
    return types_.records[apply(types_.intern(type))];
}

GenericArgument TypeSubstitution::argument(const GenericArgument &source)
{
    if (source.is_pack()) {
        std::vector<GenericArgument> elements;
        for (const auto &element : source.pack())
            elements.emplace_back(argument(element));
        return GenericArgument { std::move(elements) };
    }
    return source.is_type() ? GenericArgument { apply(source.type_id()) }
                            : GenericArgument { constant(source.constant()) };
}

std::vector<Implements> TypeSubstitution::expand(Implements bound)
{
    const auto symbol = types_.records[bound.subject].parameter;
    const auto pack = bindings_.packs.find(symbol);
    if (pack == bindings_.packs.end())
        return { Implements(apply(bound.subject), apply(bound.interface)) };
    std::vector<Implements> result;
    result.reserve(pack->second.size());
    if (pack->second.empty())
        return result;
    // Expand tuple tails and substitute other parameters once. A bare use
    // of the constrained pack in its own bound denotes the current element.
    const auto interface = apply(bound.interface);
    for (const auto &element : pack->second) {
        TypeSubstitution item(types_, std::span { &symbol, 1 }, element.type_id());
        result.emplace_back(element.type_id(), item.apply(interface));
    }
    return result;
}

ConstantExpression TypeSubstitution::constant(const ConstantExpression &expression)
{
    if (expression.kind == ConstantExpression::Kind::TypeIdentity) {
        auto result = expression;
        bool dependent = false;
        for (auto &argument : result.argument_types) {
            argument = apply(*argument);
            dependent |= TypeAnalysis(types_).inspect(*argument).dependent;
        }
        if (!dependent)
            return ConstantExpression::boolean_value(
                types_.equivalent(*result.argument_types[0], *result.argument_types[1]));
        return result;
    }
    if (expression.kind == ConstantExpression::Kind::Application
        || expression.kind == ConstantExpression::Kind::Pack) {
        auto result = expression;
        bool concrete = true;
        for (std::size_t i = 0; i < result.argument_types.size(); ++i) {
            if (result.argument_types[i]) {
                result.argument_types[i] = apply(*result.argument_types[i]);
                concrete &= !TypeAnalysis(types_).inspect(*result.argument_types[i]).dependent;
            } else {
                result.elements[i]
                    = std::make_shared<const ConstantExpression>(constant(*result.elements[i]));
                concrete &= !result.elements[i]->dependent();
            }
        }
        if (result.result_type)
            result.result_type = apply(*result.result_type);
        if (result.kind == ConstantExpression::Kind::Application && concrete
            && !defer_constant_applications_ && types_.constant_application) {
            auto evaluate_application = types_.constant_application;
            return evaluate_application(types_, result);
        }
        return result;
    }
    if (expression.kind == ConstantExpression::Kind::Deferred)
        return expression.left->kind == ConstantExpression::Kind::Invalid
            ? expression
            : constant(*expression.left);
    auto result = expression;
    if (result.result_type)
        result.result_type = apply(*result.result_type);
    if (result.kind == ConstantExpression::Kind::Parameter)
        return ryo::compiler::substitute_constant(result, bindings_.constants);
    if (result.kind == ConstantExpression::Kind::Aggregate)
        result.aggregate_type = apply(result.aggregate_type);
    if (result.type_operand) {
        result.type_operand = apply(*result.type_operand);
        types_.complete_instances();
        if (const auto layout = storage_layout(types_, *result.type_operand)) {
            const auto value
                = result.kind == ConstantExpression::Kind::Size ? layout->size : layout->alignment;
            result = ConstantExpression::integer_value(*BigInt::parse(std::to_string(value)));
            result.integer_type = ConstantIntegerType { 64, false, true };
        }
    }
    if (result.left)
        result.left = std::make_shared<const ConstantExpression>(constant(*result.left));
    const bool logical_binary = result.kind == ConstantExpression::Kind::Binary
        && (result.operation == ScalarOperator::LogicalAnd
            || result.operation == ScalarOperator::LogicalOr);
    if (logical_binary) {
        if (const auto value = evaluate(*result.left))
            if (const auto *boolean = std::get_if<bool>(&*value);
                boolean && *boolean == (result.operation == ScalarOperator::LogicalOr))
                return ConstantExpression::boolean_value(*boolean);
    }
    const auto saved_deferral = defer_constant_applications_;
    defer_constant_applications_ |= logical_binary && result.left->dependent();
    if (result.right)
        result.right = std::make_shared<const ConstantExpression>(constant(*result.right));
    defer_constant_applications_ = saved_deferral;
    for (auto &element : result.elements)
        element = std::make_shared<const ConstantExpression>(constant(*element));
    return ryo::compiler::substitute_constant(result, { });
}

void HIRTypeTable::complete_instances()
{
    while (next_instance_ < instances_.size())
        complete_instance(instances_[next_instance_++]);
}

void HIRTypeTable::complete_instance(TypeId id)
{
    const auto found = instance_states_.find(id);
    if (found == instance_states_.end() || found->second.revision == definition_revision_
        || found->second.completing)
        return;
    const auto &type = records[id];
    const auto definition = definitions_.find(type.symbol);
    if (definition == definitions_.end())
        return;
    const auto &source = records[definition->second];
    if (source.parameters.size() != type.arguments.size())
        return;
    auto &state = found->second;
    state.completing = true;
    GenericBindings bindings;
    for (std::size_t index = 0; index < source.parameters.size(); ++index)
        bindings.bind(source.parameters[index].symbol, type.arguments[index]);
    TypeSubstitution substitution(*this, bindings);
    auto instance = source;
    instance.id = id;
    instance.arguments = type.arguments;
    instance.span = type.span;
    instance.constraints.substitute(*this, substitution);
    for (auto &parameter : instance.parameters)
        if (parameter.constant_type)
            parameter.constant_type = substitution.apply(*parameter.constant_type);
    for (auto &field : instance.fields)
        field.type = substitution.apply(field.type);
    if (instance.declared_alignment_expression)
        instance.declared_alignment_expression = std::make_shared<const ConstantExpression>(
            substitution.constant(*instance.declared_alignment_expression));
    for (auto &field : instance.fields)
        if (field.declared_alignment_expression)
            field.declared_alignment_expression = std::make_shared<const ConstantExpression>(
                substitution.constant(*field.declared_alignment_expression));
    for (auto &variant : instance.variants)
        if (variant.payload.has_value())
            variant.payload = substitution.apply(*variant.payload);
    for (auto &method : instance.interface_methods) {
        method.constraints.substitute(*this, substitution);
        for (auto &parameter : method.generic_parameters)
            if (parameter.constant_type)
                parameter.constant_type = substitution.apply(*parameter.constant_type);
        for (auto &parameter : method.parameter_types)
            parameter = substitution.apply(parameter);
        if (method.return_type.has_value())
            method.return_type = substitution.apply(*method.return_type);
        for (auto &effect : method.uses_bounds)
            effect = substitution.apply(effect);
    }
    for (auto &interface : instance.embedded_interfaces)
        interface = substitution.apply(interface);
    if (instance.underlying.has_value())
        instance.underlying = substitution.apply(*instance.underlying);
    if (instance.enum_underlying.has_value())
        instance.enum_underlying = substitution.apply(*instance.enum_underlying);
    const auto materialize_alignment
        = [](const std::shared_ptr<const ConstantExpression> &expression)
        -> std::optional<std::uint64_t> {
        if (!expression)
            return std::nullopt;
        const auto integer = concrete_integer(*expression);
        if (!integer || integer->is_negative() || integer->is_zero())
            return std::nullopt;
        const auto value = integer->to_uint64();
        return value && (*value & (*value - 1)) == 0 ? value : std::nullopt;
    };
    const auto report_invalid_alignment = [&](SourceSpan span) {
        const auto duplicate
            = std::ranges::find_if(constant_diagnostics, [&](const DiagnosticRecord &diagnostic) {
                  return diagnostic.span.file_index == span.file_index
                      && diagnostic.span.begin_offset == span.begin_offset
                      && diagnostic.span.end_offset == span.end_offset
                      && diagnostic.message
                      == "alignment must be a positive power-of-two compile-time constant";
              });
        if (duplicate == constant_diagnostics.end())
            constant_diagnostics.emplace_back(DiagnosticPhase::Semantic, span,
                "alignment must be a positive power-of-two compile-time constant");
    };
    if (!instance.declared_alignment && instance.declared_alignment_expression
        && !instance.declared_alignment_expression->dependent()) {
        instance.declared_alignment = materialize_alignment(instance.declared_alignment_expression);
        if (!instance.declared_alignment)
            report_invalid_alignment(instance.span);
    }
    for (auto &field : instance.fields) {
        if (!field.declared_alignment && field.declared_alignment_expression
            && !field.declared_alignment_expression->dependent()) {
            field.declared_alignment = materialize_alignment(field.declared_alignment_expression);
            if (!field.declared_alignment)
                report_invalid_alignment(field.span);
        }
    }
    records[id] = std::move(instance);
    state.revision = definition_revision_;
    state.completing = false;
}

TypeId HIRTypeTable::resolve_alias(TypeId id) const
{
    std::unordered_set<TypeId> seen;
    while (id < records.size() && records[id].declaration_kind == TypeDecl::Kind::Alias
        && records[id].underlying.has_value() && seen.insert(id).second)
        id = *records[id].underlying;
    return id;
}

bool HIRTypeTable::incomplete(TypeId id) const
{
    std::unordered_set<TypeId> seen;
    while (id < records.size() && seen.insert(id).second) {
        const auto &type = records[id];
        if (type.kind == HIRType::Kind::Void)
            return true;
        if (type.kind != HIRType::Kind::Named)
            return false;
        if (type.declaration_kind == TypeDecl::Kind::Unknown)
            return true;
        if (type.is_newtype() && type.fields.size() == 1)
            id = type.fields.front().type;
        else if (type.underlying)
            id = *type.underlying;
        else
            return false;
    }
    return false;
}

bool compatible_shape(const HIRType &a, const HIRType &b, bool conversion)
{
    if (a.kind != b.kind || a.read_only != b.read_only || a.c_variadic != b.c_variadic
        || a.tuple_pack != b.tuple_pack || a.symbol != b.symbol || a.parameter != b.parameter
        || a.effect_declaration != b.effect_declaration || a.effect_kind != b.effect_kind
        || a.arguments.size() != b.arguments.size()
        || a.array_length.has_value() != b.array_length.has_value()
        || (!a.symbol && !a.parameter && !a.effect_declaration && a.name != b.name))
        return false;
    return a.function_effects == b.function_effects
        || (conversion && a.kind == HIRType::Kind::Function
            && std::ranges::all_of(a.function_effects,
                [&](TypeId effect) { return std::ranges::contains(b.function_effects, effect); }));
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
    if (a.kind == HIRType::Kind::Inference || b.kind == HIRType::Kind::Inference)
        return false;
    if (!compatible_shape(a, b) || a.array_length != b.array_length)
        return false;
    for (std::size_t index = 0; index < a.arguments.size(); ++index)
        if (a.arguments[index].is_type() != b.arguments[index].is_type()
            || (a.arguments[index].is_type()
                    ? !equivalent(a.arguments[index].type_id(), b.arguments[index].type_id())
                    : a.arguments[index] != b.arguments[index]))
            return false;
    return true;
}

std::string HIRTypeTable::display(TypeId id) const
{
    if (id >= records.size())
        return "<unknown>";
    const auto &type = records[id];
    switch (type.kind) {
    case HIRType::Kind::Inference:
        return "<inference>";
    case HIRType::Kind::Common: {
        std::string result = "Common(";
        for (const auto &argument : type.arguments) {
            if (result.size() > 7)
                result += ", ";
            result += display(argument.type_id());
        }
        return result + ")";
    }
    case HIRType::Kind::Tuple: {
        std::string result = "(";
        for (std::size_t i = 0; i < type.arguments.size(); ++i) {
            if (i)
                result += ", ";
            if (type.tuple_pack && i + 1 == type.arguments.size())
                result += "...";
            result += display(type.arguments[i].type_id());
        }
        return result + (!type.tuple_pack && type.arguments.size() == 1 ? ",)" : ")");
    }
    case HIRType::Kind::Never:
        return "Never";
    case HIRType::Kind::Void:
        return "void";
    case HIRType::Kind::Pointer:
        return type.arguments.size() == 1 ? std::string(type.read_only ? "*const " : "*")
                + display(type.arguments.front().type_id())
                                          : "*<?>";
    case HIRType::Kind::Function: {
    case HIRType::Kind::CFunction:
        std::string text = type.kind == HIRType::Kind::Function ? "func (" : "extern \"C\" func(";
        for (std::size_t index = 1; index < type.arguments.size(); ++index) {
            if (index > 1)
                text += ", ";
            text += display(type.arguments[index].type_id());
        }
        if (type.c_variadic)
            text += ", ...";
        text += ") " + display(type.arguments.front().type_id());
        if (!type.function_effects.empty()) {
            text += " uses {";
            for (size_t i = 0; i < type.function_effects.size(); ++i) {
                if (i)
                    text += ", ";
                text += display(type.function_effects[i]);
            }
            text += '}';
        }
        return text;
    }
    case HIRType::Kind::Slice:
        return type.arguments.size() == 1 ? std::string(type.read_only ? "[]const " : "[]")
                + display(type.arguments.front().type_id())
                                          : "[]<?>";
    case HIRType::Kind::Array:
        return type.arguments.size() == 1 && type.array_length.has_value() ? "["
                + (concrete_integer(*type.array_length).has_value()
                        ? concrete_integer(*type.array_length)->decimal()
                        : type.array_length->identity())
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
            result += type.arguments[index].is_type() ? display(type.arguments[index].type_id())
                                                      : type.arguments[index].encode().canonical();
        }
        result += ']';
    }
    return result;
}

} // namespace ryo::compiler
