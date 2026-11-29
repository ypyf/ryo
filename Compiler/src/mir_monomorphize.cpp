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
            key += ":";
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
        display += "]";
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
        auto instance = target;
        instance.id = next_function++;
        instance.name += "[" + key + "]";
        instance.generic_parameters.clear();
        instance.return_type = program.types.substitute(instance.return_type, bindings);
        for (auto &obligation : instance.type_constraints) {
            obligation.left = program.types.substitute(obligation.left, bindings);
            if (obligation.right.has_value())
                obligation.right = program.types.substitute(*obligation.right, bindings);
        }
        program.types.complete_instances();
        for (auto &constraint : instance.constant_constraints) {
            constraint.left = program.types.substitute_constant(constraint.left, bindings);
            if (constraint.right)
                constraint.right = program.types.substitute_constant(*constraint.right, bindings);
            if (constraint.type)
                constraint.type = program.types.substitute(*constraint.type, bindings);
            if (constraint.satisfied(program.types) != std::optional<bool> { true }) {
                diagnostics.push_back({ caller, std::nullopt, constraint.span,
                    "constant obligation is not satisfied in `" + display + "`" });
                return std::nullopt;
            }
        }
        instance.constant_constraints.clear();
        for (auto &effect : instance.effect_bounds)
            effect = program.types.substitute(effect, bindings);
        for (auto &slot : instance.slots)
            slot.type = program.types.substitute(slot.type, bindings);
        for (auto &block : instance.blocks) {
            for (auto &parameter : block.parameters) {
                parameter.type = program.types.substitute(parameter.type, bindings);
            }
            for (auto &instruction : block.instructions) {
                if (instruction.constant) {
                    const auto value = evaluate(
                        program.types.substitute_constant(*instruction.constant, bindings));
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
                instruction.type = program.types.substitute(instruction.type, bindings);
                if (instruction.print_type.has_value()) {
                    instruction.print_type
                        = program.types.substitute(*instruction.print_type, bindings);
                }
                for (auto &generic_argument : instruction.generic_arguments) {
                    if (auto *type_argument = std::get_if<TypeId>(&generic_argument.value))
                        *type_argument = program.types.substitute(*type_argument, bindings);
                    else
                        generic_argument = GenericArgument { program.types.substitute_constant(
                            generic_argument.constant(), bindings) };
                }
                for (auto &operand : instruction.type_operands)
                    operand = program.types.substitute(operand, bindings);
                if (instruction.effect_type.has_value())
                    instruction.effect_type
                        = program.types.substitute(*instruction.effect_type, bindings);
                if (instruction.continuation_result_type.has_value())
                    instruction.continuation_result_type
                        = program.types.substitute(*instruction.continuation_result_type, bindings);
                for (auto &handler : instruction.handler_bindings)
                    handler.effect_type = program.types.substitute(handler.effect_type, bindings);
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
