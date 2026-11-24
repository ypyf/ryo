#include <ryo/compiler/ir.hpp>

#include <algorithm>
#include <deque>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace ryo::compiler {

std::vector<std::string> collect_monomorphized_mir(MirProgram &program)
{
    const auto templates = program.functions;
    std::vector<std::string> diagnostics;
    std::vector<MirFunction> concrete;
    std::unordered_map<std::string, FunctionId> instances;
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
        if (function.name == "main" && function.type_parameters.empty())
            enqueue_root(function.id);
    }

    const auto equal_type = [](const TypeExpr &left, const TypeExpr &right,
                                const auto &self) -> bool {
        if (left.kind != right.kind || left.arguments.size() != right.arguments.size())
            return false;
        if (left.name != right.name || left.declaration != right.declaration
            || left.effect_declaration != right.effect_declaration) {
            return false;
        }
        for (std::size_t index = 0; index < left.arguments.size(); ++index) {
            if (!self(left.arguments[index], right.arguments[index], self))
                return false;
        }
        return true;
    };
    const auto intern = [&](const TypeExpr &expression) -> TypeId {
        const auto found = std::find_if(program.types.begin(), program.types.end(),
            [&](const MirType &type) {
                return equal_type(type.expression, expression, equal_type);
            });
        if (found != program.types.end())
            return found->id;
        const auto id = static_cast<TypeId>(program.types.size());
        program.types.push_back({ .id = id, .expression = expression });
        return id;
    };
    using Bindings = std::unordered_map<std::string, TypeId>;
    std::unordered_set<TypeId> building_types;
    std::function<TypeId(TypeId, const Bindings &)> substitute_id;
    substitute_id = [&](TypeId id, const Bindings &bindings) -> TypeId {
        if (id >= program.types.size())
            return id;
        const auto source = program.types[id];
        const auto &expression = source.expression;
        if (expression.kind == TypeExpr::Kind::Named && expression.arguments.empty()) {
            if (const auto found = bindings.find(expression.name); found != bindings.end()) {
                return found->second;
            }
        }
        auto substituted = expression;
        if (expression.kind != TypeExpr::Kind::Named && expression.arguments.empty()) {
            if (const auto found = bindings.find(expression.name); found != bindings.end()
                && found->second < program.types.size()) {
                const auto &argument = program.types[found->second].expression;
                substituted.name = argument.name;
                substituted.arguments = argument.arguments;
            }
        }
        for (auto &argument : substituted.arguments) {
            const auto argument_id = intern(argument);
            const auto mapped = substitute_id(argument_id, bindings);
            if (mapped < program.types.size())
                argument = program.types[mapped].expression;
        }
        const auto result_id = intern(substituted);
        if (substituted.kind == TypeExpr::Kind::Slice) {
            if (result_id == id || !building_types.insert(result_id).second)
                return result_id;
            program.types[result_id].fields.clear();
            for (auto field : source.fields) {
                field.type = substitute_id(field.type, bindings);
                program.types[result_id].fields.push_back(std::move(field));
            }
            building_types.erase(result_id);
            return result_id;
        }
        if (substituted.kind != TypeExpr::Kind::Named)
            return result_id;
        if (building_types.contains(result_id))
            return result_id;
        const auto definition = std::find_if(program.types.begin(), program.types.end(),
            [&](const MirType &candidate) {
                return candidate.expression.kind == TypeExpr::Kind::Named
                    && ((candidate.expression.declaration != nullptr
                            && substituted.declaration != nullptr
                            && candidate.expression.declaration == substituted.declaration)
                        || ((candidate.expression.declaration == nullptr
                                || substituted.declaration == nullptr)
                            && candidate.expression.name == substituted.name))
                    && candidate.expression.arguments.empty()
                    && !candidate.parameters.empty();
            });
        if (definition == program.types.end())
            return result_id;
        const auto template_type = *definition;
        if (template_type.parameters.size() != substituted.arguments.size())
            return result_id;
        building_types.insert(result_id);
        Bindings members;
        for (std::size_t index = 0; index < template_type.parameters.size(); ++index) {
            members.emplace(template_type.parameters[index], intern(substituted.arguments[index]));
        }
        program.types[result_id].declaration_kind = template_type.declaration_kind;
        program.types[result_id].declaration = template_type.declaration;
        program.types[result_id].parameters = template_type.parameters;
        program.types[result_id].parameter_constraints = template_type.parameter_constraints;
        program.types[result_id].layout = template_type.layout;
        program.types[result_id].fields.clear();
        program.types[result_id].variants.clear();
        program.types[result_id].underlying.reset();
        for (auto field : template_type.fields) {
            field.type = substitute_id(field.type, members);
            program.types[result_id].fields.push_back(std::move(field));
        }
        for (auto variant : template_type.variants) {
            if (variant.payload.has_value())
                variant.payload = substitute_id(*variant.payload, members);
            program.types[result_id].variants.push_back(std::move(variant));
        }
        if (template_type.underlying.has_value()) {
            program.types[result_id].underlying = substitute_id(*template_type.underlying, members);
        }
        building_types.erase(result_id);
        return result_id;
    };

    const auto instantiate = [&](const MirFunction &target,
                                 const std::vector<TypeId> &arguments) -> FunctionId {
        std::string key = std::to_string(target.id);
        for (const auto argument : arguments)
            key += ":" + std::to_string(argument);
        if (const auto found = instances.find(key); found != instances.end())
            return found->second;
        Bindings bindings;
        for (std::size_t index = 0; index < target.type_parameters.size(); ++index) {
            if (index < arguments.size())
                bindings.emplace(target.type_parameters[index], arguments[index]);
        }
        auto instance = target;
        instance.id = next_function++;
        instance.name += "[" + key + "]";
        instance.type_parameters.clear();
        instance.type_parameter_constraints.clear();
        instance.return_type = substitute_id(instance.return_type, bindings);
        for (auto &effect : instance.effect_bounds)
            effect = substitute_id(effect, bindings);
        for (auto &slot : instance.slots)
            slot.type = substitute_id(slot.type, bindings);
        for (auto &block : instance.blocks) {
            for (auto &parameter : block.parameters) {
                parameter.type = substitute_id(parameter.type, bindings);
            }
            for (auto &instruction : block.instructions) {
                instruction.type = substitute_id(instruction.type, bindings);
                if (instruction.print_type.has_value()) {
                    instruction.print_type = substitute_id(*instruction.print_type, bindings);
                }
                for (auto &type_argument : instruction.type_arguments) {
                    type_argument = substitute_id(type_argument, bindings);
                }
                if (instruction.effect_type.has_value())
                    instruction.effect_type = substitute_id(*instruction.effect_type, bindings);
                if (instruction.continuation_result_type.has_value())
                    instruction.continuation_result_type = substitute_id(
                        *instruction.continuation_result_type, bindings);
                for (auto &handler : instruction.handler_bindings)
                    handler.effect_type = substitute_id(handler.effect_type, bindings);
            }
        }
        const auto id = instance.id;
        instances.emplace(std::move(key), id);
        concrete.push_back(std::move(instance));
        by_id.emplace(id, nullptr);
        if (queued.insert(id).second)
            worklist.push_back(id);
        return id;
    };

    while (!worklist.empty()) {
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
                    const auto instance = std::find_if(concrete.begin(), concrete.end(),
                        [&](const MirFunction &candidate) {
                            return candidate.id == *instruction.callee;
                        });
                    if (instance != concrete.end())
                        target = &*instance;
                }
                if (target == nullptr) {
                    diagnostics.push_back("call refers to an unavailable MIR function");
                    continue;
                }
                if (target->type_parameters.empty()) {
                    enqueue_root(target->id);
                    continue;
                }
                Bindings bindings;
                if (instruction.type_arguments.size() != target->type_parameters.size()) {
                    diagnostics.push_back("generic call to `" + target->name
                        + "` has no complete HIR type-argument list");
                    continue;
                }
                for (std::size_t index = 0; index < target->type_parameters.size(); ++index) {
                    bindings.emplace(target->type_parameters[index], instruction.type_arguments[index]);
                }
                std::vector<TypeId> arguments;
                arguments.reserve(target->type_parameters.size());
                for (const auto &name : target->type_parameters)
                    arguments.push_back(bindings.at(name));
                instruction.callee = instantiate(*target, arguments);
                instruction.type_arguments.clear();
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
    return diagnostics;
}

} // namespace ryo::compiler
