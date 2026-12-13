#include <ryo/compiler/type_checker.hpp>

#include <algorithm>

namespace ryo::compiler {

GenericArgument TypeChecker::pack_generic_types(std::vector<GenericArgument> arguments)
{
    if (arguments.size() == 1
        && resolve_alias(type_table_.records[arguments.front().type_id()]).kind
            == HIRType::Kind::Tuple)
        return std::move(arguments.front());
    HIRType tuple;
    tuple.kind = HIRType::Kind::Tuple;
    tuple.arguments = std::move(arguments);
    return GenericArgument { type_table_.intern(std::move(tuple)) };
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
            if (dependent.kind != GenericParameter::Kind::String || !dependent.constraint)
                continue;
            const auto array = resolve_alias(type_table_.records[*dependent.constraint]);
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
    if (arguments.empty())
        return arguments;
    const auto pack = std::ranges::find(function.generic_parameter_packs, true);
    if (pack == function.generic_parameter_packs.end()) {
        const auto &ids = symbols_.parameters.at(&function);
        const auto offset = ids.size() - function.generic_parameters.size();
        return normalize_fixed_generic_arguments(std::span { ids }.subspan(offset), arguments,
            current_file_, span, "wrong number of function type arguments");
    }
    const auto fixed_count
        = static_cast<std::size_t>(pack - function.generic_parameter_packs.begin());
    if (arguments.size() < fixed_count) {
        report(current_file_, "wrong number of function type arguments", span);
        return std::nullopt;
    }
    if (arguments.size() == fixed_count)
        return arguments;

    std::vector<GenericArgument> normalized(
        arguments.begin(), arguments.begin() + static_cast<long>(fixed_count));
    for (auto index = fixed_count; index < arguments.size(); ++index) {
        if (!arguments[index].is_type()) {
            report(current_file_, "variadic generic arguments must be types", span);
            return std::nullopt;
        }
    }
    normalized.push_back(pack_generic_types(
        { arguments.begin() + static_cast<std::ptrdiff_t>(fixed_count), arguments.end() }));
    return normalized;
}

std::optional<std::vector<GenericArgument>> TypeChecker::normalize_generic_constant_arguments(
    const VarDecl &declaration, const Expr &application, std::size_t file,
    const std::unordered_map<std::string, SymbolId> &parameters)
{
    const auto &ids = symbols_.parameters.at(&declaration);
    std::vector<GenericArgument> supplied;
    const auto pack = std::ranges::find_if(
        ids, [&](SymbolId id) { return symbols_.generic_parameters.at(id).variadic; });
    if (pack == ids.end()) {
        if (application.generic_arguments.size() > ids.size()) {
            report(file, "wrong number of generic arguments", application.span);
            return std::nullopt;
        }
        std::vector<GenericArgument> explicit_arguments;
        explicit_arguments.reserve(application.generic_arguments.size());
        for (const auto &syntax : application.generic_arguments)
            explicit_arguments.push_back(resolve_generic_syntax(syntax, file, parameters));
        return normalize_fixed_generic_arguments(
            ids, explicit_arguments, file, application.span, "wrong number of generic arguments");
    } else {
        const auto pack_index = static_cast<std::size_t>(pack - ids.begin());
        if (application.generic_arguments.size() < pack_index) {
            report(file, "wrong number of generic arguments", application.span);
            return std::nullopt;
        }
        for (std::size_t index = 0; index < pack_index; ++index)
            supplied.push_back(
                resolve_generic_syntax(application.generic_arguments[index], file, parameters));
        const auto &pack_parameter = symbols_.generic_parameters.at(*pack);
        const auto tail_begin
            = application.generic_arguments.begin() + static_cast<std::ptrdiff_t>(pack_index);
        const auto tail_count = application.generic_arguments.size() - pack_index;
        if (pack_parameter.kind == GenericParameter::Kind::Type) {
            std::vector<GenericArgument> elements;
            for (auto it = tail_begin; it != application.generic_arguments.end(); ++it) {
                auto argument = resolve_generic_syntax(*it, file, parameters);
                if (!argument.is_type()) {
                    report(file, "variadic generic type argument must be a type", it->span);
                    return std::nullopt;
                }
                elements.push_back(std::move(argument));
            }
            supplied.push_back(pack_generic_types(std::move(elements)));
        } else {
            std::vector<ConstantExpression> elements;
            for (auto it = tail_begin; it != application.generic_arguments.end(); ++it) {
                if (!it->expression) {
                    report(file, "variadic generic value argument must be a constant expression",
                        it->span);
                    return std::nullopt;
                }
                auto value = resolve_constant_syntax(*it->expression, file, parameters);
                if (!value) {
                    report(file, "variadic generic value argument must be a constant expression",
                        it->span);
                    return std::nullopt;
                }
                elements.push_back(std::move(*value));
            }
            if (tail_count == 1 && elements.front().kind == ConstantExpression::Kind::Aggregate
                && resolve_alias(constant_type(elements.front())).kind == HIRType::Kind::Tuple)
                supplied.emplace_back(std::move(elements.front()));
            else {
                HIRType tuple;
                tuple.kind = HIRType::Kind::Tuple;
                for (const auto &element : elements)
                    tuple.arguments.emplace_back(
                        GenericArgument { type_table_.intern(constant_type(element)) });
                const auto tuple_id = type_table_.intern(std::move(tuple));
                supplied.emplace_back(
                    ConstantExpression::aggregate_value(tuple_id, std::move(elements)));
            }
        }
    }
    if (supplied.size() != ids.size()) {
        report(file, "wrong number of generic arguments", application.span);
        return std::nullopt;
    }
    return supplied;
}

} // namespace ryo::compiler
