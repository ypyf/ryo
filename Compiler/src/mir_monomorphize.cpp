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
    for (const auto &type : program.types) {
        if (!type.drop_function.has_value())
            continue;
        const auto drop = by_id.find(*type.drop_function);
        if (drop != by_id.end() && drop->second != nullptr
            && drop->second->type_parameters.empty())
            enqueue_root(*type.drop_function);
    }

    const auto equal_type = [](const TypeExpr &left, const TypeExpr &right,
                                const auto &self) -> bool {
        if (left.kind != right.kind || left.name != right.name
            || left.arguments.size() != right.arguments.size())
            return false;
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
        if (substituted.kind != TypeExpr::Kind::Named)
            return result_id;
        if (building_types.contains(result_id))
            return result_id;
        auto &result = program.types[result_id];
        if (result.declaration_kind != TypeDecl::Kind::Struct || !result.fields.empty()
            || !result.variants.empty() || result.underlying.has_value())
            return result_id;
        const auto definition = std::find_if(program.types.begin(), program.types.end(),
            [&](const MirType &candidate) {
                return candidate.expression.kind == TypeExpr::Kind::Named
                    && candidate.expression.name == substituted.name
                    && candidate.expression.arguments.empty()
                    && !candidate.parameters.empty();
            });
        if (definition == program.types.end())
            return result_id;
        const auto &template_type = *definition;
        if (template_type.parameters.size() != substituted.arguments.size())
            return result_id;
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
        program.types[result_id].layout = template_type.layout;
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

    const auto recompute_storage = [&](MirFunction &function) {
        const auto copy_type = [&](TypeId id, const auto &self,
                                   std::unordered_set<TypeId> &visiting) -> bool {
            if (id >= program.types.size() || !visiting.insert(id).second)
                return false;
            const auto &type = program.types[id];
            switch (type.expression.kind) {
            case TypeExpr::Kind::Unit:
            case TypeExpr::Kind::Never:
            case TypeExpr::Kind::Pointer:
            case TypeExpr::Kind::Borrow:
                return true;
            case TypeExpr::Kind::MutableBorrow:
                return false;
            case TypeExpr::Kind::Named:
                break;
            }
            if (type.declaration_kind == TypeDecl::Kind::Alias) {
                return type.underlying.has_value() && self(*type.underlying, self, visiting);
            }
            if (type.declaration_kind == TypeDecl::Kind::NewType && !type.has_copy_marker)
                return false;
            if (!type.has_copy_marker)
                return false;
            if (type.declaration_kind == TypeDecl::Kind::Struct) {
                return std::all_of(type.fields.begin(), type.fields.end(), [&](const auto &field) {
                    auto nested = visiting;
                    return self(field.type, self, nested);
                });
            }
            if (type.declaration_kind == TypeDecl::Kind::Enum) {
                return std::all_of(type.variants.begin(), type.variants.end(), [&](const auto &variant) {
                    if (!variant.payload.has_value())
                        return true;
                    auto nested = visiting;
                    return self(*variant.payload, self, nested);
                });
            }
            return type.underlying.has_value() && self(*type.underlying, self, visiting);
        };
        const auto is_copy = [&](TypeId id) {
            std::unordered_set<TypeId> visiting;
            return copy_type(id, copy_type, visiting);
        };
        for (auto &slot : function.slots) {
            slot.storage = slot.root_kind == LocationRootKind::Parameter && !is_copy(slot.type)
                ? MirStorageKind::Heap
                : MirStorageKind::Stack;
        }
        for (const auto &block : function.blocks) {
            for (const auto &instruction : block.instructions) {
                if (!instruction.destination.has_value()
                    || *instruction.destination >= function.slots.size())
                    continue;
                auto &destination = function.slots[*instruction.destination];
                switch (instruction.opcode) {
                case MirOpcode::Allocate:
                    destination.storage = MirStorageKind::Heap;
                    break;
                case MirOpcode::Call:
                    destination.storage = is_copy(instruction.type)
                        ? MirStorageKind::Stack
                        : MirStorageKind::Heap;
                    break;
                case MirOpcode::Initialize:
                case MirOpcode::Assign:
                case MirOpcode::Move:
                    if (!instruction.slots.empty()
                        && instruction.slots.back() < function.slots.size()) {
                        destination.storage = function.slots[instruction.slots.back()].storage;
                    }
                    break;
                case MirOpcode::ConstructStruct:
                case MirOpcode::ConstructEnum:
                    destination.storage = MirStorageKind::Stack;
                    break;
                default:
                    break;
                }
            }
        }
        for (auto &slot : function.slots) {
            if (slot.projections.empty())
                continue;
            const auto root = std::find_if(function.slots.begin(), function.slots.end(),
                [&](const MirSlot &candidate) {
                    return candidate.root_kind == slot.root_kind
                        && candidate.root_declaration == slot.root_declaration
                        && candidate.projections.empty();
                });
            if (root != function.slots.end())
                slot.storage = root->storage;
        }
    };

    const auto type_is_copy = [&](TypeId id, const auto &self,
                                  std::unordered_set<TypeId> &visiting) -> bool {
        if (id >= program.types.size() || !visiting.insert(id).second)
            return false;
        const auto &type = program.types[id];
        switch (type.expression.kind) {
        case TypeExpr::Kind::Unit:
        case TypeExpr::Kind::Never:
        case TypeExpr::Kind::Pointer:
        case TypeExpr::Kind::Borrow:
            return true;
        case TypeExpr::Kind::MutableBorrow:
            return false;
        case TypeExpr::Kind::Named:
            break;
        }
        if (type.declaration_kind == TypeDecl::Kind::Alias) {
            return !type.underlying.has_value() || self(*type.underlying, self, visiting);
        }
        if (!type.has_copy_marker)
            return false;
        if (type.declaration_kind == TypeDecl::Kind::NewType) {
            return type.underlying.has_value() && self(*type.underlying, self, visiting);
        }
        if (type.declaration_kind == TypeDecl::Kind::Struct) {
            return std::all_of(type.fields.begin(), type.fields.end(), [&](const auto &field) {
                auto nested = visiting;
                return self(field.type, self, nested);
            });
        }
        if (type.declaration_kind == TypeDecl::Kind::Enum) {
            return std::all_of(type.variants.begin(), type.variants.end(), [&](const auto &variant) {
                if (!variant.payload.has_value())
                    return true;
                auto nested = visiting;
                return self(*variant.payload, self, nested);
            });
        }
        return false;
    };
    const auto type_carries_borrow = [&](TypeId id, const auto &self,
                                         std::unordered_set<TypeId> &visiting) -> bool {
        if (id >= program.types.size() || !visiting.insert(id).second)
            return false;
        const auto &type = program.types[id];
        if (type.expression.kind == TypeExpr::Kind::Borrow
            || type.expression.kind == TypeExpr::Kind::MutableBorrow)
            return true;
        if (type.underlying.has_value() && self(*type.underlying, self, visiting))
            return true;
        for (const auto &field : type.fields) {
            auto nested = visiting;
            if (self(field.type, self, nested))
                return true;
        }
        for (const auto &variant : type.variants) {
            if (!variant.payload.has_value())
                continue;
            auto nested = visiting;
            if (self(*variant.payload, self, nested))
                return true;
        }
        return false;
    };
    const auto type_requires_drop = [&](TypeId id, const auto &self,
                                        std::unordered_set<TypeId> &visiting) -> bool {
        if (id >= program.types.size() || !visiting.insert(id).second)
            return false;
        const auto &type = program.types[id];
        if (type.expression.kind != TypeExpr::Kind::Named)
            return false;
        if (type.drop_function.has_value())
            return true;
        if (type.underlying.has_value() && self(*type.underlying, self, visiting))
            return true;
        for (const auto &field : type.fields) {
            auto nested = visiting;
            if (self(field.type, self, nested))
                return true;
        }
        for (const auto &variant : type.variants) {
            if (!variant.payload.has_value())
                continue;
            auto nested = visiting;
            if (self(*variant.payload, self, nested))
                return true;
        }
        return false;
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
            }
        }
        for (auto &properties : instance.symbolic_type_properties) {
            properties.predicate.reset();
        }
        for (std::size_t index = 0; index < instance.symbolic_type_properties.size(); ++index) {
            auto &properties = instance.symbolic_type_properties[index];
            if (index >= arguments.size()) {
                properties.copy = MirPropertyKnowledge::Unknown;
                properties.borrow = MirPropertyKnowledge::Unknown;
                properties.drop = MirPropertyKnowledge::Unknown;
                continue;
            }
            std::unordered_set<TypeId> copy_visiting;
            std::unordered_set<TypeId> borrow_visiting;
            std::unordered_set<TypeId> drop_visiting;
            properties.copy = type_is_copy(arguments[index], type_is_copy, copy_visiting)
                ? MirPropertyKnowledge::KnownCopy
                : MirPropertyKnowledge::KnownNonCopy;
            properties.borrow = type_carries_borrow(arguments[index], type_carries_borrow,
                                    borrow_visiting)
                ? MirPropertyKnowledge::KnownBorrow
                : MirPropertyKnowledge::KnownNoBorrow;
            properties.drop = type_requires_drop(arguments[index], type_requires_drop,
                                  drop_visiting)
                ? MirPropertyKnowledge::KnownDrop
                : MirPropertyKnowledge::KnownNoDrop;
        }
        recompute_storage(instance);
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
                if (instruction.opcode != MirOpcode::Call || !instruction.callee.has_value())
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
        for (const auto &slot : function.slots) {
            if (slot.type >= program.types.size())
                continue;
            const auto type_id = slot.type;
            const auto type_name = program.types[type_id].expression.name;
            const auto type_arguments = program.types[type_id].expression.arguments;
            const auto drop_function = program.types[type_id].drop_function;
            if (!drop_function.has_value())
                continue;
            const auto drop = by_id.find(*drop_function);
            if (drop == by_id.end() || drop->second == nullptr
                || drop->second->type_parameters.empty())
                continue;
            const auto &drop_template = *drop->second;
            if (type_arguments.size() != drop_template.type_parameters.size()) {
                diagnostics.push_back("generic Drop method for `" + type_name
                    + "` does not match its type arguments");
                continue;
            }
            std::vector<TypeId> drop_arguments;
            drop_arguments.reserve(type_arguments.size());
            for (const auto &argument : type_arguments)
                drop_arguments.push_back(intern(argument));
            const auto concrete_drop = instantiate(drop_template, drop_arguments);
            program.types[type_id].drop_function = concrete_drop;
        }
        recompute_storage(function);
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
