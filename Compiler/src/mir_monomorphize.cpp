#include <ryo/compiler/ir.hpp>

#include <algorithm>
#include <deque>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace ryo::compiler {

std::vector<MirDiagnostic> collect_monomorphized_mir(MirProgram &program)
{
    const auto templates = program.functions;
    std::vector<MirDiagnostic> diagnostics;
    std::vector<MirFunction> concrete;
    std::unordered_map<std::string, FunctionId> instances;
    std::unordered_map<FunctionId, std::vector<std::string>> instantiation_chains;
    constexpr std::size_t maximum_instantiation_depth = 64;
    constexpr std::size_t maximum_instances = 4096;
    FunctionId next_function = 0;
    for (const auto &function : templates) {
        next_function = std::max(next_function, function.id + 1);
    }

    std::unordered_map<FunctionId, const MirFunction *> by_id;
    for (const auto &function : templates) {
        by_id.emplace(function.id, &function);
    }
    std::deque<FunctionId> worklist;
    std::unordered_set<FunctionId> queued;
    const auto enqueue_root = [&](FunctionId id) {
        if (by_id.contains(id) && queued.insert(id).second)
            worklist.push_back(id);
    };
    for (const auto &function : templates) {
        if (function.is_entry && function.generic_parameters.empty())
            enqueue_root(function.id);
        if (function.is_test_entry && function.generic_parameters.empty())
            enqueue_root(function.id);
    }

    const auto instantiate
        = [&](const MirFunction &target, const std::vector<GenericArgument> &arguments,
              FunctionId caller, SourceSpan call_span) -> std::optional<FunctionId> {
        std::string key = std::to_string(target.id);
        for (const auto &argument : arguments) {
            key += ':';
            if (const auto *type = std::get_if<TypeId>(&argument.value))
                key += "t" + std::to_string(*type);
            else if (const auto value = evaluate(argument.constant())) {
                if (const auto *integer = std::get_if<BigInt>(&*value))
                    key += "i" + integer->decimal();
                else
                    key += std::get<bool>(*value) ? "b1" : "b0";
            } else {
                diagnostics.push_back({ caller, std::nullopt, call_span,
                    "generic specialization requires concrete constant arguments" });
                return std::nullopt;
            }
        }
        if (const auto found = instances.find(key); found != instances.end())
            return found->second;
        auto chain = instantiation_chains[caller];
        std::string display = target.name + "[";
        for (std::size_t i = 0; i < arguments.size(); ++i) {
            if (i != 0)
                display += ", ";
            if (const auto *type = std::get_if<TypeId>(&arguments[i].value))
                display += "type#" + std::to_string(*type);
            else
                display += arguments[i].constant().canonical();
        }
        display += ']';
        chain.push_back(display);
        if (chain.size() > maximum_instantiation_depth || instances.size() >= maximum_instances) {
            std::string message = chain.size() > maximum_instantiation_depth
                ? "generic instantiation depth limit (64) exceeded: "
                : "generic instance count limit (4096) exceeded: ";
            for (std::size_t i = 0; i < chain.size(); ++i) {
                if (i != 0)
                    message += " -> ";
                message += chain[i];
            }
            diagnostics.push_back({ caller, std::nullopt, call_span, std::move(message) });
            return std::nullopt;
        }
        GenericBindings bindings;
        for (std::size_t index = 0; index < target.generic_parameters.size(); ++index)
            bindings.bind(target.generic_parameters[index].symbol, arguments[index]);
        TypeSubstitution substitution(program.types, bindings);
        auto instance = target;
        instance.id = next_function++;
        instance.name += "[" + key + "]";
        instance.generic_parameters.clear();
        instance.return_type = substitution.apply(instance.return_type);
        instance.type_constraints.substitute(program.types, substitution);
        program.types.complete_instances();
        instance.constant_constraints.substitute(substitution);
        for (const auto &constraint : instance.constant_constraints.entries()) {
            if (constraint.satisfied(program.types) != std::optional<bool> { true }) {
                diagnostics.push_back({ caller, std::nullopt, constraint.origins.front(),
                    "constant obligation is not satisfied in `" + display + "`",
                    { constraint.origins.begin() + 1, constraint.origins.end() } });
                return std::nullopt;
            }
        }
        instance.constant_constraints = { };
        for (auto &effect : instance.effect_bounds)
            effect = substitution.apply(effect);
        for (auto &slot : instance.slots)
            slot.type = substitution.apply(slot.type);
        for (auto &block : instance.blocks) {
            for (auto &parameter : block.parameters) {
                parameter.type = substitution.apply(parameter.type);
            }
            for (auto &instruction : block.instructions) {
                if (instruction.constant) {
                    const auto value = evaluate(substitution.constant(*instruction.constant));
                    if (!value) {
                        diagnostics.push_back({ caller, block.id, instruction.span,
                            "constant expression could not be evaluated during specialization" });
                        return std::nullopt;
                    }
                    if (const auto *integer = std::get_if<BigInt>(&*value)) {
                        instruction.integer_value = *integer;
                        instruction.integer_literal = true;
                    } else {
                        instruction.text = std::get<bool>(*value) ? "true" : "false";
                    }
                    instruction.constant.reset();
                }
                if (instruction.requirement) {
                    auto &requirement = *instruction.requirement;
                    requirement.interface_type = substitution.apply(requirement.interface_type);
                    requirement.target_type = substitution.apply(requirement.target_type);
                    requirement.return_type = substitution.apply(requirement.return_type);
                    for (auto &parameter : requirement.parameter_types)
                        parameter = substitution.apply(parameter);
                    for (auto &argument : requirement.generic_arguments) {
                        if (argument.is_type())
                            argument = GenericArgument { substitution.apply(argument.type_id()) };
                        else
                            argument = GenericArgument { substitution.constant(argument.constant()) };
                    }
                }
                instruction.type = substitution.apply(instruction.type);
                if (instruction.print_type.has_value()) {
                    instruction.print_type = substitution.apply(*instruction.print_type);
                }
                for (auto &generic_argument : instruction.generic_arguments) {
                    if (auto *type_argument = std::get_if<TypeId>(&generic_argument.value))
                        *type_argument = substitution.apply(*type_argument);
                    else
                        generic_argument = GenericArgument { substitution.constant(
                            generic_argument.constant()) };
                }
                for (auto &operand : instruction.type_operands)
                    operand = substitution.apply(operand);
                if (instruction.effect_type.has_value())
                    instruction.effect_type = substitution.apply(*instruction.effect_type);
                if (instruction.continuation_result_type.has_value())
                    instruction.continuation_result_type
                        = substitution.apply(*instruction.continuation_result_type);
                for (auto &handler : instruction.handler_bindings)
                    handler.effect_type = substitution.apply(handler.effect_type);
            }
        }
        const auto id = instance.id;
        instances.emplace(std::move(key), id);
        instantiation_chains.emplace(id, std::move(chain));
        concrete.push_back(std::move(instance));
        by_id.emplace(id, nullptr);
        if (queued.insert(id).second)
            worklist.push_back(id);
        return id;
    };

    while (!worklist.empty() && diagnostics.empty()) {
        const auto source_id = worklist.front();
        worklist.pop_front();
        const auto source_entry = by_id.find(source_id);
        const MirFunction *source = source_entry == by_id.end() ? nullptr : source_entry->second;
        if (source == nullptr) {
            const auto instance = std::find_if(concrete.begin(), concrete.end(),
                [&](const MirFunction &candidate) { return candidate.id == source_id; });
            if (instance != concrete.end())
                source = &*instance;
        }
        if (source == nullptr)
            continue;
        auto function = *source;
        for (auto &block : function.blocks) {
            for (auto &instruction : block.instructions) {
                if (instruction.opcode == MirOpcode::HandleBegin) {
                    for (const auto &binding : instruction.handler_bindings)
                        for (const auto &operation : binding.operations)
                            enqueue_root(operation.function);
                }
                if (instruction.opcode != MirOpcode::Call)
                    continue;
                if (instruction.requirement) {
                    const auto requirement = *instruction.requirement;
                    const auto matches = program.instances.find(
                        program.types, requirement.interface_type, requirement.target_type);
                    if (matches.size() != 1
                        || requirement.method
                            >= program.instances.entries[matches.front().instance].methods.size()) {
                        diagnostics.push_back({ source_id, block.id, instruction.span,
                            "interface requirement has no unique concrete instance" });
                        continue;
                    }
                    instruction.callee = program.instances.entries[matches.front().instance]
                                             .methods[requirement.method];
                    instruction.generic_arguments = matches.front().arguments;
                    instruction.generic_arguments.insert(instruction.generic_arguments.end(),
                        requirement.generic_arguments.begin(), requirement.generic_arguments.end());
                    instruction.requirement.reset();
                }
                if (!instruction.callee.has_value())
                    continue;
                const auto target_it = by_id.find(*instruction.callee);
                const MirFunction *target = target_it == by_id.end() ? nullptr : target_it->second;
                if (target == nullptr) {
                    const auto instance = std::find_if(
                        concrete.begin(), concrete.end(), [&](const MirFunction &candidate) {
                            return candidate.id == *instruction.callee;
                        });
                    if (instance != concrete.end())
                        target = &*instance;
                }
                if (target == nullptr) {
                    diagnostics.push_back({ source_id, block.id, instruction.span,
                        "call refers to an unavailable MIR function" });
                    continue;
                }
                if (target->generic_parameters.empty()) {
                    enqueue_root(target->id);
                    continue;
                }
                if (instruction.generic_arguments.size() != target->generic_parameters.size()) {
                    diagnostics.push_back({ source_id, block.id, instruction.span,
                        "generic call to `" + target->name
                            + "` has no complete HIR generic-argument list" });
                    continue;
                }
                const auto instance = instantiate(
                    *target, instruction.generic_arguments, source_id, instruction.span);
                if (!instance.has_value())
                    return diagnostics;
                instruction.callee = *instance;
                instruction.generic_arguments.clear();
            }
        }
        const auto existing = std::find_if(concrete.begin(), concrete.end(),
            [&](const MirFunction &candidate) { return candidate.id == function.id; });
        if (existing == concrete.end())
            concrete.push_back(std::move(function));
        else
            *existing = std::move(function);
    }
    if (diagnostics.empty()) {
        program.functions = std::move(concrete);
    }
    program.types.complete_instances();
    return diagnostics;
}

} // namespace ryo::compiler
