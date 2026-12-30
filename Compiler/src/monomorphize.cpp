#include <ryo/compiler/ir.hpp>
#include <ryo/compiler/limits.hpp>

#include <algorithm>
#include <cassert>
#include <deque>
#include <format>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace ryo::compiler {

std::vector<DiagnosticRecord> collect_monomorphized_mir(MirProgram &program)
{
    const auto templates = program.functions;
    std::vector<DiagnosticRecord> diagnostics;
    std::vector<MirFunction> concrete;
    std::unordered_map<std::string, FunctionId> instances;
    std::unordered_map<FunctionId, std::vector<std::string>> instantiation_chains;
    constexpr std::size_t maximum_instantiation_depth = 64;
    constexpr auto maximum_instances = limits::maximum_generic_instances;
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
        if ((function.role == FunctionRole::Entry || function.role == FunctionRole::Initializer
                || function.export_symbol)
            && function.generic_parameters.empty())
            enqueue_root(function.id);
        if (function.role == FunctionRole::TestEntry && function.generic_parameters.empty())
            enqueue_root(function.id);
    }

    const auto instantiate
        = [&](const MirFunction &target, const std::vector<GenericArgument> &arguments,
              FunctionId caller, SourceSpan call_span) -> std::optional<FunctionId> {
        std::string key = std::to_string(target.id);
        for (const auto &argument : arguments) {
            key += ':';
            const auto append_identity
                = [&](const GenericArgument &value, const auto &self) -> bool {
                if (value.is_pack()) {
                    key += "p" + std::to_string(value.pack().size()) + "{";
                    for (const auto &element : value.pack())
                        if (!self(element, self))
                            return false;
                    key += '}';
                    return true;
                }
                if (value.is_type()) {
                    key += "t" + std::to_string(value.type_id());
                    return true;
                }
                const auto &constant = value.constant();
                const auto complete
                    = [](const ConstantExpression &item, const auto &nested) -> bool {
                    if (item.kind == ConstantExpression::Kind::Invalid)
                        return true;
                    if (item.kind != ConstantExpression::Kind::Aggregate)
                        return evaluate(item).has_value();
                    return std::ranges::all_of(item.elements,
                        [&](const auto &element) { return element && nested(*element, nested); });
                };
                if (!complete(constant, complete))
                    return false;
                const auto identity = constant.identity();
                key += "c" + std::to_string(identity.size()) + ":" + identity;
                return true;
            };
            if (!append_identity(argument, append_identity)) {
                diagnostics.emplace_back(caller, std::nullopt, call_span,
                    "generic specialization requires concrete constant arguments");
                return std::nullopt;
            }
        }
        if (const auto found = instances.find(key); found != instances.end())
            return found->second;
        auto chain = instantiation_chains[caller];
        std::string display = target.name + "[";
        const auto append_display = [&](const GenericArgument &value, const auto &self) -> void {
            if (value.is_pack()) {
                display += "...{";
                for (std::size_t index = 0; index < value.pack().size(); ++index) {
                    if (index != 0)
                        display += ", ";
                    self(value.pack()[index], self);
                }
                display += '}';
            } else if (value.is_type())
                display += "type#" + std::to_string(value.type_id());
            else
                display += value.constant().canonical();
        };
        for (std::size_t i = 0; i < arguments.size(); ++i) {
            if (i != 0)
                display += ", ";
            append_display(arguments[i], append_display);
        }
        display += ']';
        chain.push_back(display);
        if (chain.size() > maximum_instantiation_depth || instances.size() >= maximum_instances) {
            std::string message = chain.size() > maximum_instantiation_depth
                ? "generic instantiation depth limit (64) exceeded: "
                : std::format("generic instance count limit ({}) exceeded: ", maximum_instances);
            for (std::size_t i = 0; i < chain.size(); ++i) {
                if (i != 0)
                    message += " -> ";
                message += chain[i];
            }
            diagnostics.emplace_back(caller, std::nullopt, call_span, std::move(message));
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
        instance.constraints.substitute(program.types, substitution);
        program.types.complete_instances();
        if (!program.types.constant_diagnostics.empty()) {
            for (auto &diagnostic : program.types.constant_diagnostics)
                diagnostics.emplace_back(std::move(diagnostic));
            program.types.constant_diagnostics.clear();
            DiagnosticRecord note(
                call_span.file_index, call_span, "while instantiating function " + target.name);
            note.severity = DiagnosticSeverity::Note;
            diagnostics.push_back(std::move(note));
            return std::nullopt;
        }
        for (const auto &constraint : constant_queries(instance.constraints)) {
            if (!ConstraintEvaluator(program.types).evaluate(constraint).satisfied()) {
                const auto *binary = std::get_if<BinaryConstantConstraint>(&constraint.payload);
                diagnostics.push_back({ caller, std::nullopt, constraint.origins.front(),
                    binary && binary->kind == BinaryConstantConstraint::Kind::NotEqual
                        ? "duplicate switch case value after generic substitution in `" + display
                            + "`"
                        : "constant obligation is not satisfied in `" + display + "`",
                    { constraint.origins.begin() + 1, constraint.origins.end() } });
                return std::nullopt;
            }
        }
        for (auto &effect : instance.effect_bounds)
            effect = substitution.apply(effect);
        for (auto &slot : instance.slots)
            slot.type = substitution.apply(slot.type);
        NodeId next_instruction = 0;
        ValueId next_value = 0;
        for (const auto &block : instance.blocks) {
            for (const auto &parameter : block.parameters)
                next_value = std::max(next_value, parameter.value + 1);
            for (const auto &instruction : block.instructions) {
                next_instruction = std::max(next_instruction, instruction.id + 1);
                if (instruction.result)
                    next_value = std::max(next_value, *instruction.result + 1);
            }
        }
        for (auto &block : instance.blocks) {
            for (auto &parameter : block.parameters) {
                parameter.type = substitution.apply(parameter.type);
            }
            std::vector<MirInstruction> instructions;
            const auto materialize
                = [&](MirInstruction &instruction, const ConstantExpression &constant,
                      const auto &self) -> bool {
                instruction.constant.reset();
                if (constant.kind != ConstantExpression::Kind::Aggregate) {
                    const auto value = evaluate(constant);
                    if (!value)
                        return false;
                    instruction.opcode = MirOpcode::Constant;
                    if (const auto *integer = std::get_if<BigInt>(&*value)) {
                        if (const auto bits = program.types.float_type(instruction.type))
                            instruction.floating_value = BigFloat(*integer).rounded(*bits).words();
                        else {
                            instruction.integer_value = *integer;
                        }
                    } else if (const auto *boolean = std::get_if<bool>(&*value))
                        instruction.text = *boolean ? "true" : "false";
                    else if (const auto *bytes = std::get_if<std::string>(&*value))
                        instruction.text = *bytes;
                    else
                        instruction.floating_value
                            = std::get<BigFloat>(*value)
                                  .rounded(program.types.float_type(instruction.type).value_or(64))
                                  .words();
                    return true;
                }
                const auto type
                    = program.types.records[program.types.resolve_alias(instruction.type)];
                std::vector<TypeId> components;
                if (type.kind == HIRType::Kind::Tuple) {
                    instruction.opcode = MirOpcode::ConstructTuple;
                    for (const auto &argument : type.arguments)
                        components.emplace_back(argument.type_id());
                } else if (type.kind == HIRType::Kind::Array) {
                    instruction.opcode = MirOpcode::ConstructArray;
                    components.assign(constant.elements.size(), type.arguments.front().type_id());
                } else if (type.declaration_kind == TypeDecl::Kind::Enum) {
                    instruction.opcode = MirOpcode::ConstructEnum;
                    const auto variant = std::ranges::find(
                        type.variants, constant.variant_name, &HIRVariant::name);
                    if (variant == type.variants.end())
                        return false;
                    instruction.variant = variant->declaration;
                    if (variant->payload)
                        components.emplace_back(*variant->payload);
                } else {
                    instruction.opcode = MirOpcode::ConstructStruct;
                    for (const auto &name : constant.member_names) {
                        const auto field = std::ranges::find(type.fields, name, &HIRField::name);
                        if (field == type.fields.end())
                            return false;
                        components.emplace_back(field->type);
                        instruction.members.emplace_back(field->declaration);
                    }
                }
                if (components.size() != constant.elements.size())
                    return false;
                for (std::size_t i = 0; i < components.size(); ++i) {
                    MirInstruction child;
                    child.id = next_instruction++;
                    child.result = next_value++;
                    child.scope = instruction.scope;
                    child.span = instruction.span;
                    child.type = components[i];
                    if (!self(child, *constant.elements[i], self))
                        return false;
                    instruction.operands.emplace_back(*child.result);
                    instructions.emplace_back(std::move(child));
                }
                return true;
            };
            for (auto &instruction : block.instructions) {
                instruction.type = substitution.apply(instruction.type);
                if (instruction.constant) {
                    const auto *constant_value
                        = std::get_if<ConstantExpression>(&*instruction.constant);
                    if (!constant_value)
                        continue;
                    const auto constant = substitution.constant(*constant_value);
                    if (!materialize(instruction, constant, materialize)) {
                        diagnostics.emplace_back(caller, block.id, instruction.span,
                            "constant expression could not be evaluated during specialization");
                        return std::nullopt;
                    }
                }
                if (instruction.interface_call) {
                    auto &requirement = *instruction.interface_call;
                    requirement.map_signature([&](TypeId id) { return substitution.apply(id); });
                    requirement.constraints.substitute(program.types, substitution);
                    for (auto &argument : requirement.generic_arguments) {
                        argument = substitution.argument(argument);
                    }
                }
                if (instruction.diagnostic_type.has_value()) {
                    instruction.diagnostic_type = substitution.apply(*instruction.diagnostic_type);
                }
                for (auto &generic_argument : instruction.generic_arguments) {
                    generic_argument = substitution.argument(generic_argument);
                }
                for (auto &operand : instruction.type_operands)
                    operand = substitution.apply(operand);
                if (instruction.effect_type.has_value())
                    instruction.effect_type = substitution.apply(*instruction.effect_type);
                if (instruction.continuation_result_type.has_value())
                    instruction.continuation_result_type
                        = substitution.apply(*instruction.continuation_result_type);
                for (auto &clause : instruction.catch_clauses) {
                    clause.pattern.effect_type = substitution.apply(clause.pattern.effect_type);
                    if (clause.pattern.arguments)
                        for (auto &argument : *clause.pattern.arguments)
                            argument = substitution.argument(argument);
                }
                for (auto &handler : instruction.handler_bindings) {
                    handler.effect_type = substitution.apply(handler.effect_type);
                    for (auto &operation : handler.operations) {
                        operation.receiver_type = substitution.apply(operation.receiver_type);
                        for (auto &argument : operation.arguments)
                            argument = substitution.argument(argument);
                    }
                }
                instructions.emplace_back(std::move(instruction));
            }
            block.instructions = std::move(instructions);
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

    struct OperationUse {
        TypeId effect;
        std::string name;
        std::vector<GenericArgument> arguments;
    };
    const auto flatten_packs = [](const std::vector<GenericArgument> &arguments) {
        std::vector<GenericArgument> flattened;
        for (const auto &argument : arguments) {
            if (argument.is_pack())
                flattened.insert(flattened.end(), argument.pack().begin(), argument.pack().end());
            else
                flattened.emplace_back(argument);
        }
        return flattened;
    };
    std::vector<OperationUse> operations;
    struct PendingDispatch {
        FunctionId owner;
        NodeId instruction;
        TypeId effect;
        HandlerBinding::Operation operation;
        SourceSpan span;
        std::size_t visited = 0;
    };
    std::vector<PendingDispatch> pending;
    while (diagnostics.empty()) {
        if (worklist.empty()) {
            for (auto &dispatch : pending) {
                while (dispatch.visited < operations.size()) {
                    const auto &operation = operations[dispatch.visited++];
                    if (operation.effect != dispatch.effect
                        || operation.name != dispatch.operation.name)
                        continue;
                    auto arguments = dispatch.operation.arguments;
                    const auto operation_arguments = flatten_packs(operation.arguments);
                    arguments.insert(
                        arguments.end(), operation_arguments.begin(), operation_arguments.end());
                    const auto *target = by_id.at(dispatch.operation.function);
                    if (arguments.size() != target->generic_parameters.size()) {
                        diagnostics.emplace_back(dispatch.owner, std::nullopt, dispatch.span,
                            "effect operation dispatch has incomplete generic arguments");
                        break;
                    }
                    const auto id = instantiate(*target, arguments, dispatch.owner, dispatch.span);
                    if (!id)
                        break;
                    for (auto &function : concrete)
                        if (function.id == dispatch.owner)
                            for (auto &block : function.blocks)
                                for (auto &instruction : block.instructions)
                                    if (instruction.id == dispatch.instruction)
                                        for (auto &binding : instruction.handler_bindings)
                                            if (binding.effect_type == dispatch.effect) {
                                                auto resolved = dispatch.operation;
                                                resolved.function = *id;
                                                resolved.arguments.clear();
                                                resolved.operation_parameter_count = 0;
                                                resolved.operation_arguments = operation_arguments;
                                                binding.operations.push_back(std::move(resolved));
                                            }
                }
            }
            if (worklist.empty() || !diagnostics.empty())
                break;
        }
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
        ValueId next_value = 0;
        NodeId next_instruction = 0;
        for (const auto &block : function.blocks) {
            for (const auto &parameter : block.parameters)
                next_value = std::max(next_value, parameter.value + 1);
            for (const auto &instruction : block.instructions) {
                next_instruction = std::max(next_instruction, instruction.id + 1);
                if (instruction.result)
                    next_value = std::max(next_value, *instruction.result + 1);
            }
        }
        for (auto &block : function.blocks) {
            std::vector<std::pair<NodeId, MirInstruction>> conversions;
            for (auto &instruction : block.instructions) {
                if (instruction.opcode == MirOpcode::Perform && instruction.effect_type
                    && instruction.effect_operation) {
                    instruction.generic_arguments = flatten_packs(instruction.generic_arguments);
                    OperationUse use { *instruction.effect_type, *instruction.effect_operation,
                        instruction.generic_arguments };
                    if (std::ranges::none_of(operations, [&](const auto &existing) {
                            return existing.effect == use.effect && existing.name == use.name
                                && existing.arguments == use.arguments;
                        }))
                        operations.push_back(std::move(use));
                }
                if (instruction.opcode == MirOpcode::HandleBegin) {
                    for (auto &binding : instruction.handler_bindings) {
                        std::erase_if(binding.operations, [&](const auto &operation) {
                            if (!operation.operation_parameter_count)
                                return false;
                            pending.push_back({ source_id, instruction.id, binding.effect_type,
                                operation, instruction.span });
                            return true;
                        });
                    }
                    for (auto &binding : instruction.handler_bindings)
                        for (auto &operation : binding.operations) {
                            const auto target = by_id.find(operation.function);
                            if (target == by_id.end() || !target->second) {
                                enqueue_root(operation.function);
                                continue;
                            }
                            if (target->second->generic_parameters.empty()) {
                                enqueue_root(operation.function);
                                continue;
                            }
                            if (operation.arguments.size()
                                != target->second->generic_parameters.size()) {
                                diagnostics.emplace_back(source_id, block.id, instruction.span,
                                    "effect dispatch has incomplete generic arguments");
                                continue;
                            }
                            if (const auto id = instantiate(*target->second, operation.arguments,
                                    source_id, instruction.span)) {
                                operation.function = *id;
                                operation.arguments.clear();
                            }
                        }
                }
                if (instruction.opcode == MirOpcode::FunctionAddress && instruction.callee) {
                    const auto target = by_id.find(*instruction.callee);
                    if (target != by_id.end() && !target->second->generic_parameters.empty()) {
                        if (const auto id = instantiate(*target->second,
                                instruction.generic_arguments, source_id, instruction.span)) {
                            instruction.callee = *id;
                            instruction.generic_arguments.clear();
                        }
                    } else
                        enqueue_root(*instruction.callee);
                }
                if (instruction.opcode != MirOpcode::Call)
                    continue;
                if (instruction.interface_call) {
                    const auto requirement = *instruction.interface_call;
                    const auto *method = std::get_if<InterfaceMethodCall>(&requirement.dispatch);
                    const auto evidence = method
                        ? program.instances.resolve(program.types, method->owner)
                        : program.instances.resolve_equality(program.types,
                              requirement.parameter_types.at(0), requirement.parameter_types.at(1));
                    if (const auto *intrinsic = std::get_if<IntrinsicEquality>(&evidence)) {
                        const auto common = intrinsic->common;
                        for (std::size_t i = 0; i < 2; ++i) {
                            if (program.types.equivalent(requirement.parameter_types[i], common))
                                continue;
                            MirInstruction conversion;
                            conversion.id = next_instruction++;
                            conversion.scope = instruction.scope;
                            conversion.opcode = MirOpcode::Convert;
                            conversion.type = common;
                            conversion.result = next_value++;
                            conversion.operands = { instruction.operands[i] };
                            conversion.span = instruction.span;
                            instruction.operands[i] = *conversion.result;
                            conversions.emplace_back(instruction.id, std::move(conversion));
                        }
                        instruction.opcode = MirOpcode::Binary;
                        instruction.scalar_operator = ScalarOperator::Equal;
                        instruction.interface_call.reset();
                        continue;
                    }
                    const auto *match = std::get_if<InstanceMatch>(&evidence);
                    const auto slot = method ? method->method : 0;
                    if (!match
                        || slot >= program.instances.entries[match->instance].methods.size()) {
                        diagnostics.emplace_back(source_id, block.id, instruction.span,
                            "interface requirement has no unique concrete instance");
                        continue;
                    }
                    const auto &implementation = program.instances.entries[match->instance];
                    if (slot < implementation.variadic_methods.size()
                        && implementation.variadic_methods[slot]) {
                        assert(requirement.variadic_arity);
                        const auto arity = *requirement.variadic_arity;
                        const auto &shapes = *implementation.variadic_methods[slot];
                        const auto shape = shapes.find(arity);
                        if (shape == shapes.end()) {
                            diagnostics.emplace_back(source_id, block.id, instruction.span,
                                "interface variadic arity was not checked");
                            continue;
                        }
                        instruction.callee = shape->second;
                    } else {
                        instruction.callee = implementation.methods[slot];
                    }
                    instruction.generic_arguments = match->arguments;
                    for (std::size_t index = 0; index < requirement.generic_arguments.size();
                        ++index) {
                        const auto &argument = requirement.generic_arguments[index];
                        if (index < requirement.generic_parameters.size()
                            && requirement.generic_parameters[index].variadic) {
                            if (argument.is_pack())
                                instruction.generic_arguments.insert(
                                    instruction.generic_arguments.end(), argument.pack().begin(),
                                    argument.pack().end());
                        } else
                            instruction.generic_arguments.emplace_back(argument);
                    }
                    if (const auto targets = implementation.specialized_methods.find(slot);
                        targets != implementation.specialized_methods.end()) {
                        const auto found
                            = std::ranges::find(targets->second, instruction.generic_arguments,
                                &InterfaceInstance::Specialization::arguments);
                        if (found == targets->second.end()) {
                            diagnostics.emplace_back(source_id, block.id, instruction.span,
                                "interface call has no checked specialization");
                            continue;
                        }
                        instruction.callee = found->function;
                        instruction.generic_arguments.clear();
                    }
                    instruction.interface_call.reset();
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
                    diagnostics.emplace_back(source_id, block.id, instruction.span,
                        "call refers to an unavailable MIR function");
                    continue;
                }
                if (target->generic_parameters.empty()) {
                    enqueue_root(target->id);
                    continue;
                }
                if (instruction.generic_arguments.size() != target->generic_parameters.size()) {
                    diagnostics.emplace_back(source_id, block.id, instruction.span,
                        "generic call to `" + target->name
                            + "` has no complete HIR generic-argument list");
                    continue;
                }
                const auto instance = instantiate(
                    *target, instruction.generic_arguments, source_id, instruction.span);
                if (!instance.has_value())
                    return diagnostics;
                instruction.callee = *instance;
                instruction.generic_arguments.clear();
            }
            if (!conversions.empty()) {
                std::vector<MirInstruction> lowered;
                lowered.reserve(block.instructions.size() + conversions.size());
                auto next = conversions.begin();
                for (auto &instruction : block.instructions) {
                    while (next != conversions.end() && next->first == instruction.id)
                        lowered.push_back(std::move((next++)->second));
                    lowered.push_back(std::move(instruction));
                }
                block.instructions = std::move(lowered);
            }
        }
        for (auto &block : function.blocks)
            for (auto &instruction : block.instructions)
                if (instruction.static_handler) {
                    const auto target = by_id.find(*instruction.static_handler);
                    if (target != by_id.end() && target->second
                        && !target->second->generic_parameters.empty())
                        instruction.static_handler.reset();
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
    for (auto &diagnostic : program.types.constant_diagnostics)
        diagnostics.emplace_back(std::move(diagnostic));
    program.types.constant_diagnostics.clear();
    return diagnostics;
}

} // namespace ryo::compiler
