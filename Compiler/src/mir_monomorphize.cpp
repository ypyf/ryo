#include <ryo/compiler/ir.hpp>

#include <algorithm>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace ryo::compiler {

std::vector<std::string> monomorphize_mir(MirProgram &program)
{
    const auto templates = program.functions;
    std::vector<std::string> diagnostics;
    std::vector<MirFunction> concrete = templates;
    std::unordered_map<std::string, FunctionId> instances;
    FunctionId next_function = 0;
    for (const auto &function : templates) {
        next_function = std::max(next_function, function.id + 1);
    }

    const auto equal_type = [](const TypeExpr &left, const TypeExpr &right,
                               const auto &self) -> bool {
        if (left.kind != right.kind || left.name != right.name
            || left.arguments.size() != right.arguments.size()) return false;
        for (std::size_t index = 0; index < left.arguments.size(); ++index) {
            if (!self(left.arguments[index], right.arguments[index], self)) return false;
        }
        return true;
    };
    const auto intern = [&](const TypeExpr &expression) -> TypeId {
        const auto found = std::find_if(program.types.begin(), program.types.end(),
            [&](const MirType &type) {
                return equal_type(type.expression, expression, equal_type);
            });
        if (found != program.types.end()) return found->id;
        const auto id = static_cast<TypeId>(program.types.size());
        program.types.push_back({ .id = id, .expression = expression });
        return id;
    };
    using Bindings = std::unordered_map<std::string, TypeId>;
    std::unordered_set<TypeId> building_types;
    std::function<TypeId(TypeId, const Bindings &)> substitute_id;
    substitute_id = [&](TypeId id, const Bindings &bindings) -> TypeId {
        if (id >= program.types.size()) return id;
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
            if (mapped < program.types.size()) argument = program.types[mapped].expression;
        }
        const auto result_id = intern(substituted);
        if (substituted.kind != TypeExpr::Kind::Named) return result_id;
        if (building_types.contains(result_id)) return result_id;
        auto &result = program.types[result_id];
        if (result.declaration_kind != TypeDecl::Kind::Struct || !result.fields.empty()
            || !result.variants.empty() || result.underlying.has_value()) return result_id;
        const auto definition = std::find_if(program.types.begin(), program.types.end(),
            [&](const MirType &candidate) {
                return candidate.expression.kind == TypeExpr::Kind::Named
                    && candidate.expression.name == substituted.name
                    && candidate.expression.arguments.empty()
                    && !candidate.parameters.empty();
            });
        if (definition == program.types.end()) return result_id;
        const auto template_type = *definition;
        if (template_type.parameters.size() != substituted.arguments.size()) return result_id;
        building_types.insert(result_id);
        Bindings members;
        for (std::size_t index = 0; index < template_type.parameters.size(); ++index) {
            members.emplace(template_type.parameters[index], intern(substituted.arguments[index]));
        }
        program.types[result_id].declaration_kind = template_type.declaration_kind;
        program.types[result_id].has_copy_marker = template_type.has_copy_marker;
        program.types[result_id].parameters = template_type.parameters;
        program.types[result_id].parameter_constraints = template_type.parameter_constraints;
        program.types[result_id].drop_function = template_type.drop_function;
        for (auto field : template_type.fields) {
            field.type = substitute_id(field.type, members);
            program.types[result_id].fields.push_back(std::move(field));
        }
        for (auto variant : template_type.variants) {
            if (variant.payload.has_value()) variant.payload = substitute_id(*variant.payload, members);
            program.types[result_id].variants.push_back(std::move(variant));
        }
        if (template_type.underlying.has_value()) {
            program.types[result_id].underlying = substitute_id(*template_type.underlying, members);
        }
        building_types.erase(result_id);
        return result_id;
    };

    const auto infer = [&](const TypeExpr &pattern, TypeId actual,
                           const MirFunction &target, Bindings &bindings,
                           const auto &self) -> bool {
        if (actual >= program.types.size()) return false;
        const auto type = program.types[actual].expression;
        const auto is_parameter = std::find(target.type_parameters.begin(),
            target.type_parameters.end(), pattern.name) != target.type_parameters.end();
        if (pattern.kind == TypeExpr::Kind::Named && pattern.arguments.empty()
            && is_parameter && bindings.contains(pattern.name)) {
            return bindings.at(pattern.name) == actual;
        }
        if (pattern.kind == TypeExpr::Kind::Named && pattern.arguments.empty()
            && is_parameter) {
            bindings.emplace(pattern.name, actual);
            return true;
        }
        if (pattern.kind != TypeExpr::Kind::Named && is_parameter
            && pattern.kind == type.kind) {
            const auto pointee = TypeExpr { TypeExpr::Kind::Named, type.name,
                type.arguments, { } };
            return self(TypeExpr { TypeExpr::Kind::Named, pattern.name, { }, { } },
                intern(pointee), target, bindings, self);
        }
        if (pattern.kind != type.kind || pattern.name != type.name
            || pattern.arguments.size() != type.arguments.size()) return false;
        for (std::size_t index = 0; index < pattern.arguments.size(); ++index) {
            if (!self(pattern.arguments[index], intern(type.arguments[index]),
                    target, bindings, self)) {
                return false;
            }
        }
        return true;
    };

    for (std::size_t function_index = 0; function_index < concrete.size(); ++function_index) {
        auto function = concrete[function_index];
        if (!function.type_parameters.empty()) continue;
        std::unordered_map<ValueId, TypeId> values;
        for (const auto &block : function.blocks) {
            for (const auto &parameter : block.parameters) values.emplace(parameter.value, parameter.type);
            for (const auto &instruction : block.instructions) {
                if (instruction.result.has_value()) values.emplace(*instruction.result, instruction.type);
            }
        }
        for (auto &block : function.blocks) {
            for (auto &instruction : block.instructions) {
                if (instruction.opcode != MirOpcode::Call || !instruction.callee.has_value()) continue;
                const auto target = std::find_if(templates.begin(), templates.end(),
                    [&](const MirFunction &candidate) { return candidate.id == *instruction.callee; });
                if (target == templates.end() || target->type_parameters.empty()) continue;
                Bindings bindings;
                for (std::size_t index = 0; index < instruction.type_arguments.size()
                    && index < target->type_parameters.size(); ++index) {
                    bindings.emplace(target->type_parameters[index], instruction.type_arguments[index]);
                }
                for (std::size_t index = 0; index < instruction.operands.size()
                    && index < target->parameter_slots.size(); ++index) {
                    const auto actual = values.find(instruction.operands[index]);
                    if (actual == values.end()) continue;
                    const auto parameter = target->parameter_slots[index];
                    if (parameter >= target->slots.size()) continue;
                    const auto pattern_id = target->slots[parameter].type;
                    if (pattern_id < program.types.size()) {
                        infer(program.types[pattern_id].expression, actual->second,
                            *target, bindings, infer);
                    }
                }
                std::vector<TypeId> arguments;
                for (const auto &name : target->type_parameters) {
                    if (!bindings.contains(name)) {
                        diagnostics.push_back("cannot infer concrete type for generic function `"
                            + target->name + "`");
                        break;
                    }
                    arguments.push_back(bindings.at(name));
                }
                if (arguments.size() != target->type_parameters.size()) continue;
                std::string key = std::to_string(target->id);
                for (const auto argument : arguments) key += ":" + std::to_string(argument);
                auto found = instances.find(key);
                if (found == instances.end()) {
                    auto instance = *target;
                    instance.id = next_function++;
                    instance.name += "[" + key + "]";
                    instance.type_parameters.clear();
                    instance.type_parameter_constraints.clear();
                    instance.return_type = substitute_id(instance.return_type, bindings);
                    for (auto &slot : instance.slots) {
                        slot.type = substitute_id(slot.type, bindings);
                    }
                    for (auto &inner : instance.blocks) {
                        for (auto &parameter : inner.parameters) {
                            parameter.type = substitute_id(parameter.type, bindings);
                        }
                        for (auto &operation : inner.instructions) {
                            operation.type = substitute_id(operation.type, bindings);
                            if (operation.print_type.has_value()) {
                                operation.print_type = substitute_id(*operation.print_type, bindings);
                            }
                            for (auto &type_argument : operation.type_arguments) {
                                type_argument = substitute_id(type_argument, bindings);
                            }
                        }
                    }
                    found = instances.emplace(key, instance.id).first;
                    concrete.push_back(std::move(instance));
                }
                instruction.callee = found->second;
                instruction.type_arguments.clear();
            }
        }
        concrete[function_index] = std::move(function);
    }
    if (diagnostics.empty()) program.functions = std::move(concrete);
    return diagnostics;
}

} // namespace ryo::compiler
