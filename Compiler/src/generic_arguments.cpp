#include <ryo/compiler/type_checker.hpp>

#include <algorithm>

namespace ryo::compiler {

const Parameter *TypeChecker::runtime_pack(const Expr &expression)
{
    if (expression.kind != Expr::Kind::Name)
        return nullptr;
    const auto *binding = local_binding(expression.value);
    if (!binding || !binding->pack)
        return nullptr;
    facts_.pack_references.insert_or_assign(&expression, binding->pack);
    return binding->pack;
}

std::optional<std::vector<GenericArgument>> TypeChecker::generic_pack(
    const GenericArgumentSyntax &syntax,
    const std::unordered_map<std::string, SymbolId> &parameters) const
{
    const auto name
        = syntax.type && syntax.type->kind == TypeExpr::Kind::Named && !syntax.type->qualifier
        ? syntax.type->name
        : syntax.expression && syntax.expression->kind == Expr::Kind::Name
        ? syntax.expression->value
        : std::string { };
    const auto parameter = parameters.find(name);
    if (parameter == parameters.end())
        return std::nullopt;
    const auto found = effect_arguments_.packs.find(parameter->second);
    if (found == effect_arguments_.packs.end())
        return std::nullopt;
    return found->second;
}

std::vector<GenericArgument> TypeChecker::expand_generic_arguments(
    const std::vector<GenericArgumentSyntax> &syntax, std::size_t file,
    const std::unordered_map<std::string, SymbolId> &parameters)
{
    std::vector<GenericArgument> result;
    for (const auto &argument : syntax) {
        if (argument.expansion) {
            const auto pack = generic_pack(argument, parameters);
            if (!pack)
                report(file, "generic argument expansion requires a parameter pack", argument.span);
            else
                result.insert(result.end(), pack->begin(), pack->end());
        } else
            result.emplace_back(resolve_generic_syntax(argument, file, parameters));
    }
    return result;
}

std::optional<std::vector<GenericArgument>> TypeChecker::normalize_fixed_generic_arguments(
    std::span<const SymbolId> parameters, const std::vector<GenericArgument> &arguments,
    std::size_t file_index, SourceSpan span, std::string_view arity_error)
{
    if (arguments.size() > parameters.size()) {
        report(file_index, std::string(arity_error), span);
        return std::nullopt;
    }
    if (arguments.size() == parameters.size())
        return arguments;

    const auto omitted = parameters.size() - arguments.size();
    for (std::size_t index = 0; index < arguments.size(); ++index) {
        const auto &parameter = symbols_.generic_parameters.at(parameters[omitted + index]);
        if ((parameter.kind == GenericParameter::Kind::Type) != arguments[index].is_type()) {
            report(file_index, std::string(arity_error), span);
            return std::nullopt;
        }
    }

    std::vector<GenericArgument> normalized;
    normalized.reserve(parameters.size());

    for (std::size_t missing = 0; missing < omitted; ++missing) {
        const auto id = parameters[missing];
        const auto &parameter = symbols_.generic_parameters.at(id);
        std::optional<ConstantExpression> inferred;
        for (std::size_t index = omitted; index < parameters.size(); ++index) {
            const auto &dependent = symbols_.generic_parameters.at(parameters[index]);
            if (dependent.kind != GenericParameter::Kind::String || !dependent.constant_type)
                continue;
            const auto array = resolve_alias(type_table_.records[*dependent.constant_type]);
            if (array.kind != HIRType::Kind::Array || !array.array_length
                || array.array_length->kind != ConstantExpression::Kind::Parameter
                || array.array_length->parameter != id)
                continue;

            const auto &value = arguments[index - omitted].constant();
            if (value.result_type || value.kind == ConstantExpression::Kind::Aggregate) {
                const auto type = resolve_alias(constant_type(value));
                if (type.kind == HIRType::Kind::Array && type.array_length)
                    inferred = *type.array_length;
            } else if (const auto scalar = evaluate(value)) {
                if (const auto *bytes = std::get_if<std::string>(&*scalar))
                    inferred = ConstantExpression::integer_value(
                        BigInt(static_cast<std::int64_t>(bytes->size())));
            }
        }
        if (!inferred || parameter.kind != GenericParameter::Kind::Integer) {
            report(file_index, std::string(arity_error), span);
            return std::nullopt;
        }
        normalized.emplace_back(std::move(*inferred));
    }

    normalized.insert(normalized.end(), arguments.begin(), arguments.end());
    return normalized;
}

std::optional<std::vector<GenericArgument>> TypeChecker::normalize_function_generic_arguments(
    const FuncDecl &function, const std::vector<GenericArgument> &arguments, SourceSpan span)
{
    const auto &ids = symbols_.parameters.at(&function);
    const auto offset = function_parameter_offset(function);
    const auto count = function.generic_parameters.size()
        - (!function.generic_parameters.empty() && function.generic_parameters.back() == "$args");
    const auto parameters = std::span { ids }.subspan(offset, count);
    return normalize_generic_parameter_arguments(
        parameters, arguments, current_file_, span, "wrong number of function type arguments");
}

std::optional<std::vector<GenericArgument>> TypeChecker::normalize_generic_parameter_arguments(
    std::span<const SymbolId> parameters, const std::vector<GenericArgument> &arguments,
    std::size_t file, SourceSpan span, std::string_view arity_error)
{
    const auto pack = std::ranges::find_if(
        parameters, [&](SymbolId id) { return symbols_.generic_parameters.at(id).variadic; });
    if (pack == parameters.end())
        return normalize_fixed_generic_arguments(parameters, arguments, file, span, arity_error);
    const auto position = static_cast<std::size_t>(pack - parameters.begin());
    const auto suffix = parameters.size() - position - 1;
    if (arguments.size() < position + suffix) {
        report(file, std::string(arity_error), span);
        return std::nullopt;
    }
    const auto tail = arguments.size() - suffix;
    std::vector<GenericArgument> result;
    result.reserve(position + 1 + suffix);
    for (std::size_t index = 0; index < position; ++index)
        result.emplace_back(arguments[index]);
    std::vector<GenericArgument> elements;
    for (std::size_t index = position; index < tail; ++index) {
        if (arguments[index].is_pack())
            elements.insert(
                elements.end(), arguments[index].pack().begin(), arguments[index].pack().end());
        else
            elements.emplace_back(arguments[index]);
    }
    if (std::ranges::any_of(elements, [](const auto &element) { return !element.is_type(); })) {
        report(file, "type parameter pack requires type arguments", span);
        return std::nullopt;
    }
    result.emplace_back(std::move(elements));
    for (std::size_t index = tail; index < arguments.size(); ++index)
        result.emplace_back(arguments[index]);
    return result;
}

std::optional<std::vector<GenericArgument>> TypeChecker::normalize_generic_constant_arguments(
    const VarDecl &declaration, const Expr &application, std::size_t file,
    const std::unordered_map<std::string, SymbolId> &parameters)
{
    const auto &ids = symbols_.parameters.at(&declaration);
    auto supplied = expand_generic_arguments(application.generic_arguments, file, parameters);
    const auto pack = std::ranges::find_if(
        ids, [&](SymbolId id) { return symbols_.generic_parameters.at(id).variadic; });
    if (pack == ids.end()) {
        const auto omitted = ids.size() > supplied.size() ? ids.size() - supplied.size() : 0;
        for (std::size_t index = 0; index < supplied.size() && index + omitted < ids.size();
            ++index) {
            const auto &parameter = symbols_.generic_parameters.at(ids[index + omitted]);
            if (parameter.kind != GenericParameter::Kind::Type && supplied[index].is_type()) {
                const auto syntax_index = index;
                report(file, "generic value argument must be a constant expression",
                    application.generic_arguments[syntax_index].span);
                return std::nullopt;
            }
        }
        return normalize_fixed_generic_arguments(
            ids, supplied, file, application.span, "wrong number of generic arguments");
    }
    const auto fixed = static_cast<std::size_t>(pack - ids.begin());
    if (supplied.size() < fixed) {
        report(file, "wrong number of generic arguments", application.span);
        return std::nullopt;
    }
    std::vector<GenericArgument> elements;
    elements.reserve(supplied.size() - fixed);
    for (std::size_t index = fixed; index < supplied.size(); ++index)
        elements.emplace_back(supplied[index]);
    supplied.erase(supplied.begin() + static_cast<std::ptrdiff_t>(fixed), supplied.end());
    supplied.emplace_back(std::move(elements));
    return supplied;
}

} // namespace ryo::compiler
