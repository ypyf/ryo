#include <ranges>
#include <ryo/compiler/control_flow.hpp>
#include <ryo/compiler/ir.hpp>

#include <algorithm>
#include <limits>
#include <map>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace ryo::compiler {
namespace {

using Effects = std::set<TypeId>;

using Arguments = std::vector<std::variant<TypeId, std::string>>;
using Requirement = std::tuple<TypeId, std::optional<std::string>, Arguments>;
using Requirements = std::set<Requirement>;
Arguments arguments(const std::vector<GenericArgument> &values)
{
    Arguments result;
    for (const auto &argument : values) {
        if (argument.is_type())
            result.emplace_back(argument.type_id());
        else
            result.emplace_back(argument.encode().identity());
    }
    return result;
}

using Summary = std::unordered_map<FunctionId, Requirements>;

struct Provider {
    Requirement operation;
    FunctionId handler;
    // Number of nearer installations of this effect, including dynamic ones.
    std::size_t depth;
    ValueId receiver;
    auto operator<=>(const Provider &) const = default;
};
using Environment = std::vector<Provider>;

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
        // Keep the source bodies immutable while building specializations. A
        // recursive call must see the same body and requirements as its caller.
        requirements_ = requirements();
        std::map<std::size_t, MirFunction> rewritten;
        const auto count = program_.functions.size();
        for (std::size_t i = 0; i < count; ++i) {
            const auto &source = program_.functions[i];
            auto function = source;
            const bool devirtualized = devirtualize(function);
            if (source.role == FunctionRole::Handler || !has_handlers(source)) {
                if (devirtualized)
                    rewritten.emplace(i, std::move(function));
                continue;
            }
            auto &rewritten_function = rewritten.emplace(i, std::move(function)).first->second;
            simplify(rewritten_function, { });
        }
        for (auto &[index, function] : rewritten)
            program_.functions[index] = std::move(function);

        const auto remaining = requirements();
        for (auto &function : program_.functions) {
            Effects row;
            for (const auto &requirement : remaining.at(function.id))
                row.insert(std::get<0>(requirement));
            function.effect_bounds.assign(row.begin(), row.end());
        }
        for (auto &function : program_.functions)
            if (has_handlers(function))
                simplify_complete_scopes(function);
        prune();
    }

private:
    MirProgram &program_;
    FunctionId next_function_ = 0;
    std::unordered_map<FunctionId, std::size_t> positions_;
    Summary requirements_;
    std::unordered_map<FunctionId, std::optional<FunctionId>> direct_;
    std::map<std::pair<FunctionId, Environment>, FunctionId> specialized_;
    std::unordered_set<FunctionId> closed_;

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

    static bool has_handlers(const MirFunction &function)
    {
        for (const auto &block : function.blocks)
            for (const auto &instruction : block.instructions)
                if (instruction.opcode == MirOpcode::HandleBegin)
                    return true;
        return false;
    }

    bool ordinary_effect(TypeId effect) const
    {
        return program_.types.records[program_.types.resolve_alias(effect)].effect_kind
            == HIRType::EffectKind::Ordinary;
    }

    [[nodiscard]] std::optional<TypeId> unit_type() const
    {
        for (std::size_t index = 0; index < program_.types.records.size(); ++index)
            if (is_unit_type(program_.types.records[index]))
                return static_cast<TypeId>(index);
        return std::nullopt;
    }

    // A same-block chain of private, whole-slot copies preserves the exact
    // continuation result. No other work may follow a tail resumption.
    bool tail_resume(MirFunction &function, MirBlock &block, std::size_t index) const
    {
        auto &end = *block.terminator;
        if (end.kind != MirTerminatorKind::Return)
            return false;
        auto &instructions = block.instructions;
        const auto &resume = instructions[index];
        auto value = resume.result;
        for (auto i = index + 1; i < instructions.size(); i += 2) {
            if (!value || i + 1 == instructions.size())
                return false;
            const auto &store = instructions[i];
            const auto &load = instructions[i + 1];
            if (store.opcode != MirOpcode::Initialize || store.operands.front() != *value
                || load.opcode != MirOpcode::Read || load.variant
                || load.slots.front() != *store.destination || load.type != resume.type)
                return false;
            const auto &slot = function.slots[*store.destination];
            if ((slot.root_kind != LocationRootKind::Local
                    && slot.root_kind != LocationRootKind::Temporary)
                || !slot.projections.empty() || slot.type != resume.type)
                return false;
            value = load.result;
        }
        if (!is_unit_type(program_.types.records[function.return_type])
            && (end.operands.size() != 1 || value != end.operands.front()))
            return false;
        end.operands = resume.operands;
        const auto first = instructions.begin() + static_cast<long>(index);
        std::erase_if(function.pointer_facts, [&](const auto &fact) {
            return std::any_of(first, instructions.end(),
                [&](const auto &instruction) { return instruction.result == fact.value; });
        });
        instructions.erase(first, instructions.end());
        return true;
    }

    // An automatic adapter that just forwards its parameters to a pure
    // implementation need not survive as another cross-unit call.
    std::optional<FunctionId> forwarded_target(const MirFunction &function) const
    {
        if (function.blocks.size() != 1 || function.inline_policy != InlinePolicy::Default)
            return std::nullopt;
        const auto &block = function.blocks.front();
        const auto count = function.parameter_slots.size();
        if (block.instructions.size() != count + 1)
            return std::nullopt;
        const auto &call = block.instructions.back();
        if (call.opcode != MirOpcode::Call || !call.callee || call.operands.size() != count
            || !requirements_.at(*call.callee).empty())
            return std::nullopt;
        const auto &target = get(*call.callee);
        if (target.role != FunctionRole::Ordinary || target.closure || target.external_c_abi
            || target.parameter_slots.size() != count || target.return_type != function.return_type)
            return std::nullopt;
        const auto &result = block.terminator->operands;
        if (result.empty() ? !is_unit_type(program_.types.records[function.return_type])
                           : result.size() != 1 || result.front() != call.result)
            return std::nullopt;
        for (std::size_t i = 0; i < count; ++i) {
            const auto &read = block.instructions[i];
            if (read.opcode != MirOpcode::Read || read.variant || read.result != call.operands[i]
                || read.slots.front() != function.parameter_slots[i]
                || read.type != target.slots[target.parameter_slots[i]].type)
                return std::nullopt;
        }
        return call.callee;
    }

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
        devirtualize(function);
        bool resumed = false;
        for (auto &block : function.blocks) {
            const auto &instructions = block.instructions;
            std::size_t i = 0;
            for (; i < instructions.size(); ++i) {
                const auto &instruction = instructions[i];
                if (instruction.opcode == MirOpcode::Resume)
                    break;
                if (instruction.opcode == MirOpcode::HandleBegin
                    || instruction.opcode == MirOpcode::Catch
                    || (instruction.opcode == MirOpcode::FunctionAddress
                        && !instruction.slots.empty()))
                    return std::nullopt;
                // Only addresses rooted outside this frame can outlive it.
                // ArrayToSlice preserves an existing pointer's provenance.
                if (instruction.opcode == MirOpcode::AddressOf) {
                    const auto root = function.slots[instruction.slots.front()].root_kind;
                    if (root != LocationRootKind::Indirect && root != LocationRootKind::Global)
                        return std::nullopt;
                }
            }
            if (i == instructions.size()) {
                if (block.terminator->kind == MirTerminatorKind::Return)
                    return std::nullopt;
                continue;
            }
            if (!tail_resume(function, block, i))
                return std::nullopt;
            resumed = true;
        }
        if (!resumed)
            return std::nullopt;
        function.return_type = *result;
        if (const auto target = forwarded_target(function)) {
            direct_[handler] = target;
            return target;
        }
        function.name += "$direct";
        function.role = FunctionRole::Ordinary;
        const auto id = append(std::move(function));
        requirements_[id] = requirements_.at(handler);
        direct_[handler] = id;
        return id;
    }

    // A direct operation has no runtime mask. Its entire implementation must
    // be closed over ordinary effects, including calls made by other providers.
    // Unfinished specializations cannot establish this proof.
    bool closed(FunctionId root)
    {
        std::vector<FunctionId> pending { root };
        std::unordered_set<FunctionId> visited;
        while (!pending.empty()) {
            const auto id = pending.back();
            pending.pop_back();
            if (closed_.contains(id) || !visited.insert(id).second)
                continue;
            const auto &function = get(id);
            if (const auto found = requirements_.find(id); found != requirements_.end()) {
                for (const auto &requirement : found->second)
                    if (ordinary_effect(std::get<0>(requirement)))
                        return false;
                // External declarations have no MIR body. Their checked row is
                // the complete proof available to this pass.
                if (function.external_symbol)
                    continue;
            }
            if (function.blocks.empty())
                return false;
            std::optional<Values> values;
            for (const auto &block : function.blocks)
                for (const auto &instruction : block.instructions) {
                    if (instruction.opcode == MirOpcode::Call) {
                        if (!instruction.callee)
                            return false;
                        pending.push_back(*instruction.callee);
                    } else if (instruction.opcode == MirOpcode::IndirectCall) {
                        if (!values)
                            values = value_types(function);
                        if (may_suspend(instruction, *values))
                            return false;
                    } else if (instruction.opcode == MirOpcode::Resume
                        || (instruction.opcode == MirOpcode::Perform
                            && ordinary_effect(*instruction.effect_type)))
                        return false;
                }
        }
        closed_.insert(visited.begin(), visited.end());
        return true;
    }

    // Select only concrete operations reachable from the callee's escaping
    // row. A local installation can introduce an outer dependency even if the
    // callee never performs that operation itself.
    void specialize_call(MirInstruction &call, const Environment &environment)
    {
        if (environment.empty() || !call.callee || get(*call.callee).external_symbol)
            return;
        const auto &row = requirements_.at(*call.callee);
        if (row.empty())
            return;
        Requirements needed = row;
        std::vector<Requirement> pending(row.begin(), row.end());
        while (!pending.empty()) {
            auto operation = std::move(pending.back());
            pending.pop_back();
            for (const auto &entry : environment) {
                if (entry.operation != operation)
                    continue;
                for (const auto &dependency : requirements_.at(entry.handler))
                    if (needed.insert(dependency).second)
                        pending.push_back(dependency);
            }
        }
        Environment entries;
        std::map<ValueId, ValueId> receivers;
        for (auto entry : environment) {
            if (!needed.contains(entry.operation))
                continue;
            // Normalize by the first use of each receiver. The cache key
            // records sharing, independent of caller-local SSA numbering.
            const auto [receiver, inserted]
                = receivers.try_emplace(entry.receiver, receivers.size());
            if (inserted)
                call.operands.push_back(entry.receiver);
            entry.receiver = receiver->second;
            entries.push_back(std::move(entry));
        }
        if (!entries.empty())
            call.callee = specialize(*call.callee, std::move(entries));
    }

    void specialize_operation(MirInstruction &instruction, const Environment &environment)
    {
        const auto effect = *instruction.effect_type;
        // Suspending operations require their continuation frame even when a
        // concrete provider is available.
        if (is_deferred_operation(program_.types, effect, *instruction.effect_operation))
            return;
        const Requirement key { effect, instruction.effect_operation,
            arguments(instruction.generic_arguments) };
        const auto entry = std::ranges::find_if(environment, [&](const auto &candidate) {
            return candidate.depth == 0 && candidate.operation == key;
        });
        if (entry == environment.end())
            return;
        const auto target = direct(entry->handler);
        if (!target)
            return;
        auto call = instruction;
        call.opcode = MirOpcode::Call;
        call.callee = *target;
        call.operands.insert(call.operands.begin(), entry->receiver);
        call.effect_type.reset();
        call.effect_operation.reset();
        call.static_handler.reset();
        call.continuation_result_type.reset();
        call.generic_arguments.clear();

        // Mask the whole selected installation, leaving outer installations
        // of the same effect and sibling effects available for forwarding.
        if (!closed(*target)) {
            Environment outer;
            for (auto candidate : environment) {
                if (std::get<0>(candidate.operation) == effect) {
                    if (!candidate.depth)
                        continue;
                    --candidate.depth;
                }
                outer.push_back(std::move(candidate));
            }
            specialize_call(call, outer);
            if (!closed(*call.callee))
                return;
        }
        instruction = std::move(call);
    }

    FunctionId specialize(FunctionId source, Environment entries)
    {
        const auto key = std::pair { source, entries };
        if (const auto found = specialized_.find(key); found != specialized_.end())
            return found->second;
        auto function = get(source);
        function.name += "$providers";
        function.role = FunctionRole::Ordinary;
        function.test_origin.reset();
        const auto id = append(MirFunction { });
        specialized_[key] = id;
        function.export_symbol.reset();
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
            if (entry.receiver < loads.size()) {
                entry.receiver = *loads[entry.receiver].result;
                continue;
            }
            const auto &target = get(entry.handler);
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
        if (handler.parameter_slots.empty())
            return std::nullopt;
        for (const auto &block : handler.blocks)
            for (const auto &instruction : block.instructions)
                if (instruction.opcode == MirOpcode::Resume)
                    return instruction.operands.empty()
                        ? unit_type()
                        : value_types(handler).at(instruction.operands.front());
        return std::nullopt;
    }

    using Values = std::unordered_map<ValueId, TypeId>;
    using Scopes = std::unordered_map<NodeId, const MirInstruction *>;

    static Environment providers(
        const std::vector<NodeId> &stack, const Scopes &begins, const Environment &incoming)
    {
        Environment environment;
        std::map<TypeId, std::size_t> depths;
        for (const auto scope : std::views::reverse(stack)) {
            const auto found = begins.find(scope);
            if (found == begins.end())
                continue; // Catch clauses do not install ordinary providers.
            const auto &begin = *found->second;
            for (const auto &binding : begin.handler_bindings) {
                const auto depth = depths[binding.effect_type]++;
                for (const auto &operation : binding.operations)
                    environment.push_back({ { binding.effect_type, operation.name,
                                                arguments(operation.operation_arguments) },
                        operation.function, depth, begin.operands[operation.entry] });
            }
        }
        // A recursive call may install the same provider at every level.
        // Keep a finite static prefix and leave deeper forwarding dynamic.
        Effects recursive;
        for (const auto &entry : incoming)
            if (std::ranges::any_of(
                    environment, [&](const auto &local) { return local.handler == entry.handler; }))
                recursive.insert(std::get<0>(entry.operation));
        for (auto entry : incoming) {
            const auto effect = std::get<0>(entry.operation);
            if (!recursive.contains(effect)) {
                entry.depth += depths[effect];
                environment.push_back(std::move(entry));
            }
        }
        return environment;
    }

    // Recover a unique function target through private storage. This is a
    // storage provenance proof, so it does not depend on a particular library
    // function or effect type. A slot is usable only when every direct write
    // carries the same function address and the value has no escaping use.
    static std::unordered_map<ValueId, FunctionId> function_targets(const MirFunction &function)
    {
        std::unordered_map<ValueId, FunctionId> targets;
        for (const auto &block : function.blocks)
            for (const auto &instruction : block.instructions)
                if (instruction.opcode == MirOpcode::FunctionAddress && instruction.result
                    && instruction.callee)
                    targets.emplace(*instruction.result, *instruction.callee);

        // Compute the least fixed point without treating a not-yet-proven
        // source as an unknown write. The old one-pass poisoning made a chain
        // such as slot B <- Read(slot A) depend on block order.
        for (;;) {
            std::unordered_map<SlotId, std::optional<FunctionId>> slots;
            std::unordered_set<SlotId> writable;
            for (const auto &block : function.blocks)
                for (const auto &instruction : block.instructions) {
                    if ((instruction.opcode != MirOpcode::Initialize
                            && instruction.opcode != MirOpcode::Assign)
                        || !instruction.destination || instruction.operands.empty()
                        || *instruction.destination >= function.slots.size())
                        continue;
                    const auto slot = *instruction.destination;
                    const auto &location = function.slots[slot];
                    if (!location.projections.empty()
                        || (location.root_kind != LocationRootKind::Local
                            && location.root_kind != LocationRootKind::Temporary))
                        continue;
                    writable.insert(slot);
                    const auto source = targets.find(instruction.operands.back());
                    if (source == targets.end()) {
                        slots[slot].reset();
                        continue;
                    }
                    if (!slots.contains(slot))
                        slots.emplace(slot, source->second);
                    else if (slots[slot] && *slots[slot] != source->second)
                        slots[slot].reset();
                }

            auto next = targets;
            for (const auto &[slot, target] : slots)
                if (target && writable.contains(slot))
                    for (const auto &block : function.blocks)
                        for (const auto &instruction : block.instructions)
                            if (instruction.opcode == MirOpcode::Read && instruction.result
                                && instruction.slots.size() == 1
                                && instruction.slots.front() == slot)
                                next.emplace(*instruction.result, *target);
            if (next == targets)
                break;
            targets = std::move(next);
        }

        // A proven value is useful only while it stays in the private storage
        // flow or is consumed as the callee of an indirect call. Passing it to
        // a call, returning it, or placing it in aggregate/global storage is an
        // escape and invalidates the proof for that value and its copies.
        std::unordered_set<ValueId> escaped;
        std::unordered_set<SlotId> escaped_slots;
        for (const auto &block : function.blocks)
            for (const auto &instruction : block.instructions)
                for (std::size_t index = 0; index < instruction.operands.size(); ++index) {
                    const auto value = instruction.operands[index];
                    if (!targets.contains(value))
                        continue;
                    const bool private_write = (instruction.opcode == MirOpcode::Initialize
                                                   || instruction.opcode == MirOpcode::Assign)
                        && index + 1 == instruction.operands.size() && instruction.destination
                        && *instruction.destination < function.slots.size()
                        && function.slots[*instruction.destination].projections.empty()
                        && (function.slots[*instruction.destination].root_kind
                                == LocationRootKind::Local
                            || function.slots[*instruction.destination].root_kind
                                == LocationRootKind::Temporary);
                    const bool indirect_callee
                        = instruction.opcode == MirOpcode::IndirectCall && index == 0;
                    if (!private_write && !indirect_callee)
                        escaped.insert(value);
                }
        for (const auto &block : function.blocks) {
            if (block.terminator)
                for (const auto value : block.terminator->operands)
                    if (targets.contains(value))
                        escaped.insert(value);
            if (block.terminator)
                for (const auto &edge : block.terminator->successors)
                    for (const auto value : edge.arguments)
                        if (targets.contains(value))
                            escaped.insert(value);
        }
        for (const auto &block : function.blocks)
            for (const auto &definition : block.instructions)
                if (definition.opcode == MirOpcode::Read && definition.result
                    && definition.slots.size() == 1 && targets.contains(*definition.result)) {
                    for (const auto &candidate : function.blocks)
                        for (const auto &use : candidate.instructions)
                            for (std::size_t index = 0; index < use.operands.size(); ++index)
                                if (use.operands[index] == *definition.result) {
                                    const bool private_write
                                        = (use.opcode == MirOpcode::Initialize
                                              || use.opcode == MirOpcode::Assign)
                                        && index + 1 == use.operands.size() && use.destination
                                        && *use.destination < function.slots.size()
                                        && function.slots[*use.destination].projections.empty()
                                        && (function.slots[*use.destination].root_kind
                                                == LocationRootKind::Local
                                            || function.slots[*use.destination].root_kind
                                                == LocationRootKind::Temporary);
                                    if (!private_write
                                        && !(use.opcode == MirOpcode::IndirectCall && index == 0))
                                        escaped_slots.insert(definition.slots.front());
                                }
                    for (const auto &candidate : function.blocks)
                        if (candidate.terminator
                            && std::ranges::find(candidate.terminator->operands, *definition.result)
                                != candidate.terminator->operands.end())
                            escaped_slots.insert(definition.slots.front());
                }
        for (const auto value : escaped)
            targets.erase(value);
        for (const auto &[value, target] :
            std::vector<std::pair<ValueId, FunctionId>>(targets.begin(), targets.end()))
            for (const auto &block : function.blocks)
                for (const auto &instruction : block.instructions)
                    if (instruction.opcode == MirOpcode::Read && instruction.result
                        && *instruction.result == value && instruction.slots.size() == 1
                        && escaped_slots.contains(instruction.slots.front()))
                        targets.erase(value);
        return targets;
    }

    bool devirtualize(MirFunction &function) const
    {
        const auto targets = function_targets(function);
        bool changed = false;
        for (auto &block : function.blocks) {
            for (auto &instruction : block.instructions) {
                if (instruction.opcode != MirOpcode::IndirectCall || instruction.operands.empty())
                    continue;
                const auto found = targets.find(instruction.operands.front());
                if (found == targets.end())
                    continue;
                const auto &target = get(found->second);
                const auto function_value = instruction.operands.front();
                instruction.opcode = MirOpcode::Call;
                instruction.callee = found->second;
                if (target.closure)
                    instruction.closure_value = function_value;
                else
                    instruction.operands.erase(instruction.operands.begin());
                changed = true;
            }
        }
        return changed;
    }

    void simplify(MirFunction &function, const Environment &incoming)
    {
        devirtualize(function);
        Scopes begins;
        for (const auto &block : function.blocks)
            for (const auto &instruction : block.instructions)
                if (instruction.opcode == MirOpcode::HandleBegin)
                    begins.emplace(*instruction.handler_scope, &instruction);

        std::map<std::vector<NodeId>, Environment> environments;
        const auto rewrite = [&](MirInstruction &instruction) {
            const auto [found, inserted] = environments.try_emplace(instruction.handler_scopes);
            if (inserted)
                found->second = providers(instruction.handler_scopes, begins, incoming);
            if (instruction.opcode == MirOpcode::Perform)
                specialize_operation(instruction, found->second);
            else if (instruction.opcode == MirOpcode::Call)
                specialize_call(instruction, found->second);
        };
        std::unordered_map<NodeId, MirInstruction *> actions;
        for (auto &cleanup : function.cleanups)
            for (const auto id : cleanup.actions)
                actions.emplace(id, nullptr);
        for (auto &block : function.blocks) {
            for (auto &instruction : block.instructions) {
                if (auto action = actions.find(instruction.id); action != actions.end())
                    action->second = &instruction;
                else if (instruction.opcode == MirOpcode::Perform
                    || instruction.opcode == MirOpcode::Call)
                    rewrite(instruction);
            }
        }
        if (actions.empty())
            return;

        // Cleanup runs under the masks active at exit. Rewrite each invocation
        // independently. The body may suspend for an unrelated operation, and
        // that does not prevent a cleanup call from being statically dispatched.
        const auto values = value_types(function);
        std::unordered_map<NodeId, MirInstruction> replacements;
        for (const auto &cleanup : function.cleanups) {
            if (cleanup.actions.empty())
                continue;
            const auto &action = *actions.at(cleanup.actions.front());
            auto call = action;
            rewrite(call);
            bool synchronous_exits = true;
            for (const auto id : cleanup.actions) {
                auto exit_call = *actions.at(id);
                rewrite(exit_call);
                const auto environment = providers(exit_call.handler_scopes, begins, incoming);
                if (!synchronous(exit_call, values, environment)) {
                    synchronous_exits = false;
                    break;
                }
                // The cleanup protocol currently stores one argument vector
                // for all exits. Reusing the first specialized recipe is safe
                // only when every exit selected the same target and provider
                // shape. Different environments stay dynamically dispatched.
                if (exit_call.callee != call.callee
                    || exit_call.operands.size() != call.operands.size()
                    || exit_call.handler_scopes != call.handler_scopes) {
                    synchronous_exits = false;
                    break;
                }
            }
            if (!synchronous_exits)
                continue;
            if (call.callee != action.callee)
                replacements.emplace(action.id, std::move(call));
        }
        if (!replacements.empty())
            specialize_cleanups(function, values, actions, replacements);
    }

    // A cleanup's normal exits, unwind copies and error-lowering recipe
    // must agree on the exact argument order. Keep the saved source operands
    // and materialize only the new provider arguments in function storage.
    static void specialize_cleanups(MirFunction &function, const Values &values,
        const std::unordered_map<NodeId, MirInstruction *> &actions,
        const std::unordered_map<NodeId, MirInstruction> &replacements)
    {
        NodeId next_instruction = 0;
        ValueId next_value = 0;
        DeclarationId temporary = std::numeric_limits<DeclarationId>::max();
        for (const auto &slot : function.slots)
            if (slot.root_kind == LocationRootKind::Temporary)
                temporary = std::min(temporary, slot.root_declaration - 1);
        for (const auto &[value, type] : values)
            next_value = std::max(next_value, value + 1);
        for (const auto &block : function.blocks)
            for (const auto &instruction : block.instructions)
                next_instruction = std::max(next_instruction, instruction.id + 1);

        std::unordered_map<ValueId, SlotId> saved;
        std::unordered_map<NodeId, std::vector<MirInstruction>> loads;
        for (auto &cleanup : function.cleanups) {
            if (cleanup.actions.empty() || !replacements.contains(cleanup.actions.front()))
                continue;
            const auto &call = replacements.at(cleanup.actions.front());
            // Direct operations prepend their own receiver. Both forms
            // append the receivers required by the specialized target.
            const std::size_t first_argument
                = actions.at(cleanup.actions.front())->opcode == MirOpcode::Perform ? 1 : 0;
            const auto arguments_end = first_argument + cleanup.arguments.size();
            const auto receiver = [&](std::size_t index) {
                return index < first_argument || index >= arguments_end;
            };
            for (std::size_t i = 0; i < call.operands.size(); ++i) {
                if (!receiver(i))
                    continue;
                const auto value = call.operands[i];
                const auto [slot, inserted] = saved.try_emplace(value, function.slots.size());
                if (inserted)
                    function.slots.push_back({ .id = slot->second,
                        .root_kind = LocationRootKind::Temporary,
                        .root_declaration = temporary--,
                        .type = values.at(value),
                        .span = call.span });
                cleanup.arguments.insert(
                    cleanup.arguments.begin() + static_cast<long>(i), slot->second);
            }
            for (const auto id : cleanup.actions) {
                auto &action = *actions.at(id);
                auto operands = std::move(action.operands);
                const auto scope = action.scope;
                action = call;
                action.scope = scope;
                action.id = id;
                for (std::size_t i = 0; i < cleanup.arguments.size(); ++i) {
                    if (!receiver(i))
                        continue;
                    const auto slot = cleanup.arguments[i];
                    operands.insert(operands.begin() + static_cast<long>(i), next_value);
                    loads[id].push_back({ .id = next_instruction++,
                        .scope = scope,
                        .opcode = MirOpcode::Read,
                        .result = next_value++,
                        .type = function.slots[slot].type,
                        .slots = { slot },
                        .span = call.span });
                }
                action.operands = std::move(operands);
            }
        }
        for (auto &block : function.blocks) {
            std::vector<MirInstruction> rewritten;
            rewritten.reserve(block.instructions.size());
            for (auto &instruction : block.instructions) {
                if (const auto found = loads.find(instruction.id); found != loads.end())
                    for (auto &load : found->second)
                        rewritten.push_back(std::move(load));
                rewritten.push_back(std::move(instruction));
                const auto &definition = rewritten.back();
                if (definition.result && saved.contains(*definition.result))
                    rewritten.push_back({ .id = next_instruction++,
                        .scope = definition.scope,
                        .opcode = MirOpcode::Initialize,
                        .destination = saved.at(*definition.result),
                        .type = definition.type,
                        .operands = { *definition.result },
                        .span = definition.span });
            }
            block.instructions = std::move(rewritten);
        }
    }

    void simplify_complete_scopes(MirFunction &function)
    {
        std::unordered_map<ValueId, ValueId> replacements;
        std::unordered_set<NodeId> unsafe;
        const auto values = value_types(function);
        const MirControlFlow flow(function);
        Scopes begins;
        for (const auto &block : function.blocks)
            if (flow.reachable.contains(block.id))
                for (const auto &instruction : block.instructions)
                    if (instruction.opcode == MirOpcode::HandleBegin)
                        begins.emplace(*instruction.handler_scope, &instruction);
        for (const auto &block : function.blocks)
            if (flow.reachable.contains(block.id))
                for (const auto &instruction : block.instructions) {
                    if (instruction.opcode == MirOpcode::HandleEnd
                        && instruction.operands.empty()) {
                        unsafe.insert(*instruction.handler_scope);
                        continue;
                    }
                    const auto environment = providers(instruction.handler_scopes, begins, { });
                    if (synchronous(instruction, values, environment))
                        continue;
                    unsafe.insert(
                        instruction.handler_scopes.begin(), instruction.handler_scopes.end());
                }
        std::unordered_set<NodeId> removed;
        for (const auto &block : function.blocks)
            if (flow.reachable.contains(block.id))
                for (const auto &instruction : block.instructions) {
                    if (instruction.opcode != MirOpcode::HandleEnd
                        || unsafe.contains(*instruction.handler_scope))
                        continue;
                    removed.insert(*instruction.handler_scope);
                    if (instruction.result)
                        replacements[*instruction.result] = instruction.operands.front();
                }
        if (removed.empty())
            return;
        const auto erased = [&](NodeId scope) { return removed.contains(scope); };
        for (auto &cleanup : function.cleanups)
            std::erase_if(cleanup.handler_scopes, erased);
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
            for (auto &instruction : block.instructions) {
                std::erase_if(instruction.handler_scopes, erased);
                for (auto &value : instruction.operands)
                    replace(value);
            }
            for (auto &value : block.terminator->operands)
                replace(value);
            for (auto &edge : block.terminator->successors)
                for (auto &value : edge.arguments)
                    replace(value);
        }
    }

    static Values value_types(const MirFunction &function)
    {
        Values values;
        for (const auto &block : function.blocks) {
            for (const auto &parameter : block.parameters)
                values.emplace(parameter.value, parameter.type);
            for (const auto &instruction : block.instructions)
                if (instruction.result)
                    values.emplace(*instruction.result, instruction.type);
        }
        return values;
    }

    const auto &indirect_effects(const MirInstruction &call, const Values &values) const
    {
        const auto type = program_.types.resolve_alias(values.at(call.operands.front()));
        return program_.types.records[type].function_effects;
    }

    bool synchronous(const MirInstruction &instruction, const Values &values)
    {
        if (instruction.opcode == MirOpcode::Call)
            return instruction.callee && closed(*instruction.callee);
        return !may_suspend(instruction, values);
    }

    // A call may retain an effect row because the provider is selected by its
    // caller. At a complete scope, that row is synchronous when every ordinary
    // operation has a concrete provider in the current path environment. This
    // uses the same operation and masking identity as specialization.
    bool synchronous(
        const MirInstruction &instruction, const Values &values, const Environment &environment)
    {
        if (instruction.opcode != MirOpcode::Call)
            return !may_suspend(instruction, values);
        if (!instruction.callee)
            return false;
        if (closed(*instruction.callee))
            return true;
        const auto found = requirements_.find(*instruction.callee);
        if (found == requirements_.end())
            return false;
        for (const auto &requirement : found->second) {
            const auto effect = std::get<0>(requirement);
            if (!ordinary_effect(effect))
                continue;
            const auto entry = std::ranges::find_if(environment, [&](const auto &candidate) {
                return candidate.depth == 0 && candidate.operation == requirement;
            });
            if (entry == environment.end())
                return false;
            const auto target = direct(entry->handler);
            if (!target || !std::get<1>(requirement)
                || is_deferred_operation(program_.types, effect, *std::get<1>(requirement))
                || !closed(*target))
                return false;
        }
        return true;
    }

    bool may_suspend(const MirInstruction &instruction, const Values &values) const
    {
        const auto ordinary = [&](TypeId effect) { return ordinary_effect(effect); };
        switch (instruction.opcode) {
        case MirOpcode::Perform:
            return ordinary(*instruction.effect_type);
        case MirOpcode::Call:
            return !instruction.callee
                || std::ranges::any_of(get(*instruction.callee).effect_bounds, ordinary);
        case MirOpcode::IndirectCall:
            return std::ranges::any_of(indirect_effects(instruction, values), ordinary);
        case MirOpcode::Resume:
            return true;
        default:
            return false;
        }
    }

    Summary requirements() const
    {
        // These are implementation requirements. Source uses bounds and
        // function-value signatures remain checked contracts.
        Summary requirements;
        std::unordered_map<FunctionId, std::vector<FunctionId>> callers;
        std::unordered_map<FunctionId, std::unordered_map<ValueId, FunctionId>> targets;
        for (const auto &function : program_.functions) {
            auto &row = requirements[function.id];
            if (function.external_symbol)
                for (const auto effect : function.effect_bounds)
                    row.emplace(effect, std::nullopt, Arguments { });
            targets.emplace(function.id, function_targets(function));
            for (const auto &block : function.blocks)
                for (const auto &instruction : block.instructions) {
                    if (instruction.callee)
                        callers[*instruction.callee].push_back(function.id);
                    if (instruction.opcode == MirOpcode::IndirectCall
                        && !instruction.operands.empty()) {
                        const auto found
                            = targets.at(function.id).find(instruction.operands.front());
                        if (found != targets.at(function.id).end())
                            callers[found->second].push_back(function.id);
                    }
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
            Scopes begins;
            const auto values = value_types(function);
            for (const auto &block : function.blocks)
                for (const auto &instruction : block.instructions)
                    if (instruction.opcode == MirOpcode::HandleBegin
                        || instruction.opcode == MirOpcode::Catch)
                        begins.emplace(*instruction.handler_scope, &instruction);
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
                    else if (instruction.opcode == MirOpcode::IndirectCall
                        && !instruction.operands.empty()) {
                        const auto found = targets.at(id).find(instruction.operands.front());
                        if (found != targets.at(id).end()) {
                            for (const auto &requirement : requirements.at(found->second))
                                require(requirement, instruction.handler_scopes, { }, require);
                        } else {
                            for (const auto effect : indirect_effects(instruction, values))
                                require({ effect, std::nullopt, { } }, instruction.handler_scopes,
                                    { }, require);
                        }
                    }
                }
            if (row == requirements.at(id))
                continue;
            requirements[id] = std::move(row);
            for (const auto caller : callers[id])
                if (queued.insert(caller).second)
                    pending.push_back(caller);
        }
        return requirements;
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
