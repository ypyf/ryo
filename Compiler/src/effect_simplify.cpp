#include <ranges>
#include <ryo/compiler/ir.hpp>

#include <algorithm>
#include <iterator>
#include <map>
#include <set>
#include <tuple>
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
        update_requirements();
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
                    if (instruction.opcode == MirOpcode::HandleBegin
                        || instruction.opcode == MirOpcode::Catch)
                        installations_.insert(function.id);
                    if (instruction.opcode == MirOpcode::Resume
                        || instruction.opcode == MirOpcode::IndirectCall
                        || instruction.opcode == MirOpcode::HandleBegin
                        || instruction.opcode == MirOpcode::Catch)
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
                if (instruction.opcode == MirOpcode::IndirectCall
                    || instruction.opcode == MirOpcode::HandleBegin
                    || instruction.opcode == MirOpcode::Catch
                    || instruction.opcode == MirOpcode::AddressOf
                    || instruction.opcode == MirOpcode::ArrayToSlice)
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
        const auto requirements = effects_.at(handler);
        function.effect_bounds.assign(requirements.begin(), requirements.end());
        const auto id = append(std::move(function));
        effects_[id] = requirements;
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

    [[nodiscard]] std::optional<Specialization> plan(
        FunctionId root, const std::vector<Provider> &environment) const
    {
        Specialization result;
        if (ordinary(root))
            return result;

        // An operation handler runs with its own effect masked. Include the
        // handler's requirements in the plan, then continue specializing them
        // with the remaining outer providers.
        Effects shadowed;
        std::unordered_set<FunctionId> scanned;
        std::vector<FunctionId> functions { root };
        while (!functions.empty()) {
            const auto id = functions.back();
            functions.pop_back();
            if (!scanned.insert(id).second)
                continue;
            for (const auto &block : get(id).blocks)
                for (const auto &instruction : block.instructions) {
                    if (instruction.opcode == MirOpcode::HandleBegin)
                        for (const auto &binding : instruction.handler_bindings)
                            shadowed.insert(binding.effect_type);
                    if (instruction.opcode == MirOpcode::Call && instruction.callee)
                        functions.push_back(*instruction.callee);
                }
        }
        using State = std::pair<FunctionId, Effects>;
        std::set<State> visited;
        std::vector<State> pending { { root, { } } };
        std::unordered_set<const Provider *> used;
        while (!pending.empty()) {
            auto [id, masked_effects] = pending.back();
            pending.pop_back();
            if (!visited.emplace(id, masked_effects).second || ordinary(id))
                continue;
            const auto &function = get(id);
            if (function.role == FunctionRole::Handler || !function.cleanups.empty()
                || function.unwind_entry)
                return std::nullopt;
            if (function.external_symbol) {
                result.remaining.insert(
                    function.effect_bounds.begin(), function.effect_bounds.end());
                continue;
            }
            for (const auto &block : function.blocks) {
                for (const auto &instruction : block.instructions) {
                    if (instruction.opcode == MirOpcode::Resume
                        || instruction.opcode == MirOpcode::IndirectCall)
                        return std::nullopt;
                    if (instruction.opcode == MirOpcode::Perform && instruction.effect_type) {
                        const auto *entry = provider(environment, instruction);
                        if (entry && !masked_effects.contains(entry->effect)
                            && !shadowed.contains(entry->effect)) {
                            used.insert(entry);
                            auto masks = masked_effects;
                            masks.insert(entry->effect);
                            pending.emplace_back(entry->function, std::move(masks));
                        } else {
                            result.remaining.insert(*instruction.effect_type);
                        }
                    }
                    if (instruction.opcode == MirOpcode::Call) {
                        if (!instruction.callee)
                            return std::nullopt;
                        pending.emplace_back(*instruction.callee, masked_effects);
                    }
                }
            }
        }
        for (const auto &entry : environment)
            if (used.contains(&entry))
                result.entries.push_back(entry);
        return result;
    }

    void specialize_call(MirInstruction &call, const std::vector<Provider> &environment)
    {
        auto selection = plan(*call.callee, environment);
        if (!selection || selection->entries.empty())
            return;
        for (const auto &entry : selection->entries)
            call.operands.push_back(entry.receiver);
        call.callee = specialize(*call.callee, std::move(*selection));
    }

    void specialize_operation(MirInstruction &instruction, const std::vector<Provider> &environment)
    {
        const auto *entry = provider(environment, instruction);
        if (!entry)
            return;
        const auto handled_effect = entry->effect;
        replace_perform(instruction, *entry);
        std::vector<Provider> outer;
        std::ranges::copy_if(environment, std::back_inserter(outer),
            [&](const Provider &candidate) { return candidate.effect != handled_effect; });
        if (!ordinary(*instruction.callee))
            specialize_call(instruction, outer);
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
        const auto id = append(MirFunction { });
        specialized_[key] = id;
        effects_[id] = std::move(selection.remaining);
        if (control_.contains(source)) {
            control_.insert(id);
            effects_[id].insert(effects_.at(source).begin(), effects_.at(source).end());
        }
        function.effect_bounds.assign(effects_[id].begin(), effects_[id].end());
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
        auto &entry = function.blocks.front().instructions;
        entry.insert(entry.begin(), loads.begin(), loads.end());
        simplify(function, entries);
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
        const std::unordered_map<NodeId, const MirInstruction *> &begins,
        const std::vector<Provider> &incoming)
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
        for (const auto &entry : incoming)
            if (!shadowed.contains(entry.effect))
                environment.push_back(entry);
        // A direct call has no dynamic masking frame. Leave a provider dynamic
        // if an unresolved ordinary requirement could reenter its installation.
        // Error transfers cannot resume the handler computation.
        bool changed = true;
        while (changed) {
            std::set<FunctionId> dynamic;
            for (const auto &entry : environment) {
                std::vector<Provider> outer;
                std::ranges::copy_if(environment, std::back_inserter(outer),
                    [&](const Provider &candidate) { return candidate.effect != entry.effect; });
                const auto selection = plan(entry.function, outer);
                if (!selection || std::ranges::any_of(selection->remaining, [&](TypeId effect) {
                        return program_.types.records[program_.types.resolve_alias(effect)]
                                   .effect_kind
                            == HIRType::EffectKind::Ordinary;
                    }))
                    dynamic.insert(entry.function);
            }
            changed = std::erase_if(environment, [&](const Provider &entry) {
                return dynamic.contains(entry.function);
            }) != 0;
        }
        return environment;
    }

    void simplify(MirFunction &function, const std::vector<Provider> &incoming = { })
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
            const auto propagate = [&](BlockId target) {
                if (!stacks.contains(target)) {
                    stacks[target] = stack;
                    pending.push_back(target);
                } else if (stacks.at(target) != stack) {
                    conflict.insert(target);
                }
            };
            for (const auto &instruction : block.instructions) {
                if (instruction.opcode == MirOpcode::Catch)
                    for (const auto &clause : instruction.catch_clauses)
                        propagate(clause.target);
                if (instruction.opcode == MirOpcode::HandleBegin)
                    stack.push_back(*instruction.handler_scope);
                if (instruction.opcode == MirOpcode::HandleEnd) {
                    const auto found = std::ranges::find(stack, *instruction.handler_scope);
                    if (found != stack.end())
                        stack.erase(found, stack.end());
                }
            }
            for (const auto &edge : block.terminator->successors)
                propagate(edge.target);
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
                    found->second = providers(stack, begins, incoming);
                const auto &environment = found->second;
                if (instruction.opcode == MirOpcode::Perform) {
                    specialize_operation(instruction, environment);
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

    void update_requirements()
    {
        // These are implementation requirements after specialization. Source
        // uses bounds and function-value signatures remain checked contracts.
        using Arguments = std::vector<std::variant<TypeId, std::string>>;
        using Requirement = std::tuple<TypeId, std::optional<std::string>, Arguments>;
        using Requirements = std::set<Requirement>;
        const auto arguments = [](const std::vector<GenericArgument> &values) {
            Arguments result;
            for (const auto &argument : values) {
                if (argument.is_type())
                    result.emplace_back(argument.type_id());
                else
                    result.emplace_back(argument.encode().identity());
            }
            return result;
        };
        std::unordered_map<FunctionId, Requirements> requirements;
        std::unordered_map<FunctionId, std::vector<FunctionId>> callers;
        for (const auto &function : program_.functions) {
            auto &row = requirements[function.id];
            if (function.external_symbol)
                for (const auto effect : function.effect_bounds)
                    row.emplace(effect, std::nullopt, Arguments { });
            for (const auto &block : function.blocks)
                for (const auto &instruction : block.instructions) {
                    if (instruction.callee)
                        callers[*instruction.callee].push_back(function.id);
                    for (const auto &binding : instruction.handler_bindings)
                        for (const auto &operation : binding.operations)
                            callers[operation.function].push_back(function.id);
                }
        }
        std::vector<FunctionId> pending;
        std::unordered_set<FunctionId> queued;
        for (const auto &function : program_.functions) {
            pending.push_back(function.id);
            queued.insert(function.id);
        }
        while (!pending.empty()) {
            const auto id = pending.back();
            pending.pop_back();
            queued.erase(id);
            const auto &function = get(id);
            if (function.external_symbol)
                continue;
            std::unordered_map<NodeId, const MirInstruction *> begins;
            std::unordered_map<ValueId, TypeId> values;
            for (const auto &block : function.blocks) {
                for (const auto &parameter : block.parameters)
                    values.emplace(parameter.value, parameter.type);
                for (const auto &instruction : block.instructions) {
                    if (instruction.result)
                        values.emplace(*instruction.result, instruction.type);
                    if (instruction.opcode == MirOpcode::HandleBegin
                        || instruction.opcode == MirOpcode::Catch)
                        begins.emplace(*instruction.handler_scope, &instruction);
                }
            }
            Requirements row;
            using Masks = std::set<std::pair<NodeId, TypeId>>;
            const auto require
                = [&](const Requirement &requirement, const std::vector<NodeId> &scopes,
                      const Masks &masks, const auto &self) -> void {
                const auto &[effect, operation, operation_arguments] = requirement;
                for (auto index = scopes.size(); index > 0; --index) {
                    const auto scope = scopes[index - 1];
                    const auto begin = begins.find(scope);
                    if (begin == begins.end() || masks.contains({ scope, effect }))
                        continue;
                    if (begin->second->opcode == MirOpcode::Catch) {
                        for (const auto &clause : begin->second->catch_clauses) {
                            const auto &pattern = clause.pattern;
                            if (pattern.effect_type == effect
                                && (operation
                                        ? pattern.operation == *operation
                                            && (!pattern.arguments
                                                || arguments(*pattern.arguments)
                                                    == operation_arguments)
                                        : pattern.coverage == HandlerBinding::Coverage::Effect))
                                return;
                        }
                        continue;
                    }
                    bool handled = false;
                    for (const auto &binding : begin->second->handler_bindings) {
                        if (binding.effect_type != effect)
                            continue;
                        auto handler_scopes = scopes;
                        const bool error
                            = program_.types.records[program_.types.resolve_alias(effect)]
                                  .effect_kind
                            == HIRType::EffectKind::Error;
                        if (error)
                            handler_scopes.resize(index - 1);
                        auto handler_masks = masks;
                        handler_masks.emplace(scope, effect);
                        for (const auto &handler : binding.operations) {
                            if (operation
                                && (handler.name != *operation
                                    || arguments(handler.operation_arguments)
                                        != operation_arguments))
                                continue;
                            handled |= operation.has_value()
                                || binding.coverage == HandlerBinding::Coverage::Effect;
                            for (const auto &introduced : requirements.at(handler.function))
                                self(introduced, handler_scopes, handler_masks, self);
                        }
                    }
                    if (handled)
                        return;
                }
                row.insert(requirement);
            };
            for (const auto &block : function.blocks)
                for (const auto &instruction : block.instructions) {
                    if (instruction.opcode == MirOpcode::Perform && instruction.effect_type)
                        require({ *instruction.effect_type, instruction.effect_operation,
                                    arguments(instruction.generic_arguments) },
                            instruction.handler_scopes, { }, require);
                    else if (instruction.opcode == MirOpcode::Call && instruction.callee)
                        for (const auto &requirement : requirements.at(*instruction.callee))
                            require(requirement, instruction.handler_scopes, { }, require);
                    else if (instruction.opcode == MirOpcode::IndirectCall) {
                        const auto type
                            = program_.types.resolve_alias(values.at(instruction.operands.front()));
                        for (const auto effect : program_.types.records[type].function_effects)
                            require({ effect, std::nullopt, { } }, instruction.handler_scopes, { },
                                require);
                    }
                }
            if (row == requirements.at(id))
                continue;
            requirements[id] = std::move(row);
            for (const auto caller : callers[id])
                if (queued.insert(caller).second)
                    pending.push_back(caller);
        }
        for (auto &function : program_.functions) {
            Effects row;
            for (const auto &requirement : requirements.at(function.id))
                row.insert(std::get<0>(requirement));
            function.effect_bounds.assign(row.begin(), row.end());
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
