#include <ranges>
#include <ryo/compiler/ir.hpp>

#include <algorithm>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace ryo::compiler {
namespace {

using Effects = std::set<TypeId>;

struct Provider {
    TypeId effect;
    std::string operation;
    std::vector<GenericArgument> arguments;
    FunctionId function;
    ValueId receiver;
};

class EffectSimplifier {
public:
    explicit EffectSimplifier(MirProgram &program)
        : program_(program)
    {
        for (std::size_t i = 0; i < program.functions.size(); ++i) {
            positions_[program.functions[i].id] = i;
            next_function_ = std::max(next_function_, program.functions[i].id + 1);
        }
    }

    void run()
    {
        summarize();
        const auto count = program_.functions.size();
        for (std::size_t i = 0; i < count; ++i) {
            const auto &source = program_.functions[i];
            if (!installations_.contains(source.id) || source.role == FunctionRole::Handler
                || source.external_symbol || !source.cleanups.empty() || source.unwind_entry)
                continue;
            auto function = source;
            simplify(function);
            program_.functions[i] = std::move(function);
        }
        prune();
    }

private:
    MirProgram &program_;
    FunctionId next_function_ = 0;
    std::unordered_map<FunctionId, std::size_t> positions_;
    std::unordered_map<FunctionId, Effects> effects_;
    std::unordered_set<FunctionId> control_;
    std::unordered_set<FunctionId> installations_;
    std::unordered_map<FunctionId, std::optional<FunctionId>> direct_;
    using Providers = std::vector<std::pair<TypeId, FunctionId>>;
    std::map<std::pair<FunctionId, Providers>, FunctionId> specialized_;

    [[nodiscard]] const MirFunction &get(FunctionId id) const
    {
        return program_.functions[positions_.at(id)];
    }

    FunctionId append(MirFunction function)
    {
        const auto id = function.id = next_function_++;
        positions_[id] = program_.functions.size();
        program_.functions.push_back(std::move(function));
        return id;
    }

    void summarize()
    {
        std::unordered_map<FunctionId, std::vector<FunctionId>> callers;
        std::vector<FunctionId> pending;
        for (const auto &function : program_.functions) {
            auto &effects = effects_[function.id];
            if (!function.cleanups.empty() || function.unwind_entry)
                control_.insert(function.id);
            if (function.external_symbol)
                effects.insert(function.effect_bounds.begin(), function.effect_bounds.end());
            for (const auto &block : function.blocks) {
                for (const auto &instruction : block.instructions) {
                    if (instruction.opcode == MirOpcode::Perform && instruction.effect_type)
                        effects.insert(*instruction.effect_type);
                    if (instruction.opcode == MirOpcode::HandleBegin)
                        installations_.insert(function.id);
                    if (instruction.opcode == MirOpcode::Resume
                        || instruction.opcode == MirOpcode::IndirectCall
                        || instruction.opcode == MirOpcode::HandleBegin)
                        control_.insert(function.id);
                    if (instruction.opcode == MirOpcode::Call) {
                        if (instruction.callee)
                            callers[*instruction.callee].push_back(function.id);
                        else
                            control_.insert(function.id);
                    }
                }
            }
            pending.push_back(function.id);
        }
        while (!pending.empty()) {
            const auto callee = pending.back();
            pending.pop_back();
            for (const auto caller : callers[callee]) {
                const auto size = effects_[caller].size();
                effects_[caller].insert(effects_[callee].begin(), effects_[callee].end());
                const bool changed = control_.contains(callee) && control_.insert(caller).second;
                if (changed || effects_[caller].size() != size)
                    pending.push_back(caller);
            }
        }
    }

    [[nodiscard]] bool ordinary(FunctionId id) const
    {
        const auto found = effects_.find(id);
        return found != effects_.end() && found->second.empty() && !control_.contains(id);
    }

    [[nodiscard]] std::optional<TypeId> unit_type() const
    {
        for (std::size_t index = 0; index < program_.types.records.size(); ++index)
            if (is_unit_type(program_.types.records[index]))
                return static_cast<TypeId>(index);
        return std::nullopt;
    }

    // Replace only tail resumptions. Address-taking and pending cleanup require
    // a separate lifetime proof before a handler frame can end before Resume.
    std::optional<FunctionId> direct(FunctionId handler)
    {
        if (const auto found = direct_.find(handler); found != direct_.end())
            return found->second;
        direct_[handler] = std::nullopt;
        const auto &source = get(handler);
        const auto result = operation_result(source);
        if (!result || source.role != FunctionRole::Handler || !source.cleanups.empty()
            || source.unwind_entry)
            return std::nullopt;
        auto function = source;
        bool resumed = false;
        for (auto &block : function.blocks) {
            for (const auto &instruction : block.instructions) {
                if (instruction.opcode == MirOpcode::Perform
                    || instruction.opcode == MirOpcode::IndirectCall
                    || instruction.opcode == MirOpcode::HandleBegin
                    || instruction.opcode == MirOpcode::AddressOf
                    || instruction.opcode == MirOpcode::ArrayToSlice
                    || (instruction.opcode == MirOpcode::Call
                        && (!instruction.callee || !ordinary(*instruction.callee))))
                    return std::nullopt;
                if (instruction.opcode == MirOpcode::Resume
                    && &instruction != &block.instructions.back())
                    return std::nullopt;
            }
            auto &end = *block.terminator;
            const bool tail = !block.instructions.empty()
                && block.instructions.back().opcode == MirOpcode::Resume;
            if (end.kind != MirTerminatorKind::Return) {
                if (tail)
                    return std::nullopt;
                continue;
            }
            if (!tail)
                return std::nullopt;
            const auto &resume = block.instructions.back();
            const bool unit = is_unit_type(program_.types.records[function.return_type]);
            if (!unit && (end.operands.size() != 1 || resume.result != end.operands.front()))
                return std::nullopt;
            end.operands = resume.operands;
            std::erase_if(function.pointer_facts,
                [&](const auto &fact) { return resume.result == fact.value; });
            block.instructions.pop_back();
            resumed = true;
        }
        if (!resumed)
            return std::nullopt;
        function.name += "$direct";
        function.role = FunctionRole::Ordinary;
        function.return_type = *result;
        function.effect_bounds.clear();
        const auto id = append(std::move(function));
        effects_[id] = { };
        direct_[handler] = id;
        return id;
    }

    static const Provider *provider(
        const std::vector<Provider> &environment, const MirInstruction &call)
    {
        const auto found = std::ranges::find_if(environment, [&](const auto &entry) {
            return call.effect_type == entry.effect && call.effect_operation == entry.operation
                && call.generic_arguments == entry.arguments;
        });
        return found == environment.end() ? nullptr : &*found;
    }

    static void replace_perform(MirInstruction &instruction, const Provider &entry)
    {
        instruction.opcode = MirOpcode::Call;
        instruction.callee = entry.function;
        instruction.operands.insert(instruction.operands.begin(), entry.receiver);
        instruction.effect_type.reset();
        instruction.effect_operation.reset();
        instruction.static_handler.reset();
        instruction.continuation_result_type.reset();
        instruction.generic_arguments.clear();
    }

    struct Specialization {
        std::vector<Provider> entries;
        Effects remaining;
    };

    [[nodiscard]] Specialization plan(
        FunctionId root, const std::vector<Provider> &environment) const
    {
        Specialization result;
        if (environment.empty() || ordinary(root))
            return result;

        // A nested installation can shadow an incoming provider. Keep that
        // effect dynamic throughout this clone, including recursive calls.
        Effects shadowed;
        std::vector<const MirInstruction *> operations;
        std::unordered_set<FunctionId> visited;
        std::vector<FunctionId> pending { root };
        while (!pending.empty()) {
            const auto id = pending.back();
            pending.pop_back();
            if (!visited.insert(id).second || ordinary(id))
                continue;
            const auto &function = get(id);
            if (function.role == FunctionRole::Handler || function.external_symbol
                || !function.cleanups.empty() || function.unwind_entry)
                return { };
            for (const auto &block : function.blocks) {
                for (const auto &instruction : block.instructions) {
                    if (instruction.opcode == MirOpcode::Resume
                        || instruction.opcode == MirOpcode::IndirectCall)
                        return { };
                    if (instruction.opcode == MirOpcode::HandleBegin)
                        for (const auto &binding : instruction.handler_bindings)
                            shadowed.insert(binding.effect_type);
                    if (instruction.opcode == MirOpcode::Perform)
                        operations.push_back(&instruction);
                    if (instruction.opcode == MirOpcode::Call) {
                        if (!instruction.callee)
                            return { };
                        pending.push_back(*instruction.callee);
                    }
                }
            }
        }
        std::unordered_set<const Provider *> used;
        for (const auto *operation : operations) {
            const auto *entry = provider(environment, *operation);
            if (entry && !shadowed.contains(entry->effect))
                used.insert(entry);
            else if (operation->effect_type)
                result.remaining.insert(*operation->effect_type);
        }
        for (const auto &entry : environment)
            if (used.contains(&entry))
                result.entries.push_back(entry);
        return result;
    }

    void specialize_call(MirInstruction &call, const std::vector<Provider> &environment)
    {
        auto selection = plan(*call.callee, environment);
        if (selection.entries.empty())
            return;
        for (const auto &entry : selection.entries)
            call.operands.push_back(entry.receiver);
        call.callee = specialize(*call.callee, std::move(selection));
    }

    FunctionId specialize(FunctionId source, Specialization selection)
    {
        auto &entries = selection.entries;
        Providers providers;
        for (const auto &entry : entries)
            providers.emplace_back(entry.effect, entry.function);
        const auto key = std::pair { source, providers };
        if (const auto found = specialized_.find(key); found != specialized_.end())
            return found->second;
        auto function = get(source);
        function.name += "$providers";
        function.role = FunctionRole::Ordinary;
        function.test_origin.reset();
        function.failure_origin.reset();
        const auto id = append(MirFunction { });
        specialized_[key] = id;
        if (control_.contains(source)) {
            // Local handlers can translate effects. Preserve the public bound
            // and completion boundaries when the call graph contains them.
            control_.insert(id);
            effects_[id] = effects_.at(source);
        } else {
            effects_[id] = std::move(selection.remaining);
            function.effect_bounds.assign(effects_[id].begin(), effects_[id].end());
        }
        // Publish the identity before visiting calls, including recursive calls.
        function.id = id;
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
        std::unordered_set<NodeId> declarations;
        for (const auto &slot : function.slots)
            declarations.insert(slot.root_declaration);
        NodeId declaration = 0;
        std::vector<MirInstruction> loads;
        for (auto &entry : entries) {
            const auto &target = get(entry.function);
            const auto type = target.slots[target.parameter_slots.front()].type;
            const auto slot = static_cast<SlotId>(function.slots.size());
            while (declarations.contains(declaration))
                ++declaration;
            function.slots.push_back({ .id = slot,
                .root_kind = LocationRootKind::Parameter,
                .root_declaration = declaration++,
                .type = type });
            function.parameter_slots.push_back(slot);
            entry.receiver = next_value++;
            MirInstruction load;
            load.id = next_instruction++;
            load.opcode = MirOpcode::Read;
            load.result = entry.receiver;
            load.type = type;
            load.slots = { slot };
            loads.push_back(std::move(load));
        }
        for (auto &block : function.blocks) {
            for (auto &instruction : block.instructions) {
                if (instruction.opcode == MirOpcode::Perform) {
                    if (const auto *entry = provider(entries, instruction))
                        replace_perform(instruction, *entry);
                } else if (instruction.opcode == MirOpcode::Call && instruction.callee
                    && !ordinary(*instruction.callee)) {
                    specialize_call(instruction, entries);
                }
            }
        }
        auto &entry = function.blocks.front().instructions;
        entry.insert(entry.begin(), loads.begin(), loads.end());
        program_.functions[positions_.at(id)] = std::move(function);
        return id;
    }

    [[nodiscard]] std::optional<TypeId> operation_result(const MirFunction &handler) const
    {
        // Resume's input type is independent of the handling boundary's result.
        std::unordered_map<ValueId, TypeId> values;
        const MirInstruction *resume = nullptr;
        for (const auto &block : handler.blocks) {
            for (const auto &parameter : block.parameters)
                values[parameter.value] = parameter.type;
            for (const auto &instruction : block.instructions) {
                if (instruction.result)
                    values[*instruction.result] = instruction.type;
                if (instruction.opcode == MirOpcode::Resume)
                    resume = &instruction;
            }
        }
        if (!resume || handler.parameter_slots.empty())
            return std::nullopt;
        return resume->operands.empty() ? unit_type() : values.at(resume->operands.front());
    }

    std::vector<Provider> providers(const std::vector<NodeId> &stack,
        const std::unordered_map<NodeId, const MirInstruction *> &begins)
    {
        std::vector<Provider> environment;
        std::unordered_set<TypeId> shadowed;
        for (unsigned int scope : std::views::reverse(stack)) {
            const auto &begin = *begins.at(scope);
            for (const auto &binding : begin.handler_bindings) {
                if (!shadowed.insert(binding.effect_type).second)
                    continue;
                for (const auto &operation : binding.operations) {
                    if (auto target = direct(operation.function))
                        environment.push_back(
                            { binding.effect_type, operation.name, operation.operation_arguments,
                                *target, begin.operands[operation.entry] });
                }
            }
        }
        return environment;
    }

    void simplify(MirFunction &function)
    {
        std::unordered_map<NodeId, const MirInstruction *> begins;
        std::unordered_map<BlockId, std::vector<NodeId>> stacks;
        std::unordered_map<BlockId, std::size_t> blocks;
        for (std::size_t i = 0; i < function.blocks.size(); ++i) {
            blocks[function.blocks[i].id] = i;
            for (const auto &instruction : function.blocks[i].instructions)
                if (instruction.opcode == MirOpcode::HandleBegin && instruction.handler_scope)
                    begins[*instruction.handler_scope] = &instruction;
        }
        // Compute lexical binding stacks over ordinary CFG edges. Nonlocal exits
        // retain their original machinery; conflicting paths are not specialized.
        stacks[0] = { };
        std::vector<BlockId> pending { 0 };
        std::unordered_set<BlockId> conflict;
        while (!pending.empty()) {
            const auto id = pending.back();
            pending.pop_back();
            auto stack = stacks.at(id);
            const auto &block = function.blocks[blocks.at(id)];
            for (const auto &instruction : block.instructions) {
                if (instruction.opcode == MirOpcode::HandleBegin)
                    stack.push_back(*instruction.handler_scope);
                if (instruction.opcode == MirOpcode::HandleEnd) {
                    const auto found = std::ranges::find(stack, *instruction.handler_scope);
                    if (found != stack.end())
                        stack.erase(found, stack.end());
                }
            }
            for (const auto &edge : block.terminator->successors) {
                if (!stacks.contains(edge.target)) {
                    stacks[edge.target] = stack;
                    pending.push_back(edge.target);
                } else if (stacks.at(edge.target) != stack) {
                    conflict.insert(edge.target);
                }
            }
        }
        // A conflicting stack can affect all successors; leave this function unchanged.
        if (!conflict.empty())
            return;
        std::map<std::vector<NodeId>, std::vector<Provider>> environments;
        for (auto &block : function.blocks) {
            if (!stacks.contains(block.id))
                continue;
            auto stack = stacks.at(block.id);
            for (auto &instruction : block.instructions) {
                if (instruction.opcode == MirOpcode::HandleBegin) {
                    stack.push_back(*instruction.handler_scope);
                    continue;
                }
                if (instruction.opcode == MirOpcode::HandleEnd) {
                    const auto found = std::ranges::find(stack, *instruction.handler_scope);
                    if (found != stack.end())
                        stack.erase(found, stack.end());
                    continue;
                }
                if (instruction.opcode != MirOpcode::Perform
                    && instruction.opcode != MirOpcode::Call)
                    continue;
                const auto [found, inserted] = environments.try_emplace(stack);
                if (inserted)
                    found->second = providers(stack, begins);
                const auto &environment = found->second;
                if (instruction.opcode == MirOpcode::Perform) {
                    if (const auto *entry = provider(environment, instruction))
                        replace_perform(instruction, *entry);
                } else if (instruction.callee && !ordinary(*instruction.callee)) {
                    specialize_call(instruction, environment);
                }
            }
        }
        simplify_complete_scopes(function, stacks);
    }

    void simplify_complete_scopes(
        MirFunction &function, const std::unordered_map<BlockId, std::vector<NodeId>> &stacks)
    {
        std::unordered_map<ValueId, ValueId> replacements;
        std::unordered_map<NodeId, const MirInstruction *> ends;
        std::unordered_set<NodeId> unsafe;
        std::unordered_map<NodeId, NodeId> parents;
        for (const auto &block : function.blocks) {
            if (!stacks.contains(block.id))
                continue;
            auto stack = stacks.at(block.id);
            for (const auto &instruction : block.instructions) {
                if (instruction.opcode == MirOpcode::HandleBegin) {
                    if (!stack.empty())
                        parents[*instruction.handler_scope] = stack.back();
                    stack.push_back(*instruction.handler_scope);
                } else if (instruction.opcode == MirOpcode::HandleEnd) {
                    const auto scope = *instruction.handler_scope;
                    ends[scope] = &instruction;
                    if (instruction.operands.empty() || block.effect_completion_entry)
                        unsafe.insert(scope);
                    const auto found = std::ranges::find(stack, scope);
                    if (found != stack.end())
                        stack.erase(found, stack.end());
                } else if (instruction.opcode == MirOpcode::Perform
                    || instruction.opcode == MirOpcode::IndirectCall
                    || instruction.opcode == MirOpcode::Resume
                    || (instruction.opcode == MirOpcode::Call
                        && (!instruction.callee || !ordinary(*instruction.callee)))) {
                    unsafe.insert(stack.begin(), stack.end());
                }
            }
        }
        // An unremoved child still needs the enclosing boundary for completion routing.
        std::vector<NodeId> pending(unsafe.begin(), unsafe.end());
        for (const auto &[child, parent] : parents)
            if (!ends.contains(child))
                pending.push_back(child);
        while (!pending.empty()) {
            const auto scope = pending.back();
            pending.pop_back();
            if (parents.contains(scope) && unsafe.insert(parents.at(scope)).second)
                pending.push_back(parents.at(scope));
        }
        std::unordered_set<NodeId> removed;
        for (const auto &[scope, end] : ends) {
            if (unsafe.contains(scope))
                continue;
            removed.insert(scope);
            if (end->result)
                replacements[*end->result] = end->operands.front();
        }
        if (removed.empty())
            return;
        for (auto &block : function.blocks)
            std::erase_if(block.instructions, [&](const MirInstruction &instruction) {
                return instruction.handler_scope && removed.contains(*instruction.handler_scope)
                    && (instruction.opcode == MirOpcode::HandleBegin
                        || instruction.opcode == MirOpcode::HandleEnd);
            });
        const auto replace = [&](ValueId &value) {
            while (replacements.contains(value))
                value = replacements.at(value);
        };
        for (auto &fact : function.pointer_facts)
            replace(fact.value);
        for (auto &slot : function.slots) {
            if (slot.pointer_value)
                replace(*slot.pointer_value);
            for (auto &projection : slot.projections)
                if (projection.index)
                    replace(*projection.index);
        }
        for (auto &block : function.blocks) {
            for (auto &instruction : block.instructions)
                for (auto &value : instruction.operands)
                    replace(value);
            for (auto &value : block.terminator->operands)
                replace(value);
            for (auto &edge : block.terminator->successors)
                for (auto &value : edge.arguments)
                    replace(value);
        }
    }

    void prune()
    {
        std::unordered_set<FunctionId> live;
        std::vector<FunctionId> pending;
        for (const auto &function : program_.functions)
            if (function.role == FunctionRole::Entry || function.role == FunctionRole::Initializer
                || function.role == FunctionRole::TestEntry || function.export_symbol)
                pending.push_back(function.id);
        while (!pending.empty()) {
            const auto id = pending.back();
            pending.pop_back();
            if (!live.insert(id).second)
                continue;
            for (const auto &block : get(id).blocks)
                for (const auto &instruction : block.instructions) {
                    if (instruction.callee)
                        pending.push_back(*instruction.callee);
                    for (const auto &binding : instruction.handler_bindings)
                        for (const auto &operation : binding.operations)
                            pending.push_back(operation.function);
                }
        }
        std::erase_if(
            program_.functions, [&](const auto &function) { return !live.contains(function.id); });
    }
};
}

void simplify_mir_effects(MirProgram &program) { EffectSimplifier(program).run(); }
}
