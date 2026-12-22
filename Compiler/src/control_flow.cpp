#include <ryo/compiler/control_flow.hpp>

#include <algorithm>

namespace ryo::compiler {

MirControlFlow::MirControlFlow(const MirFunction &function)
{
    std::unordered_map<NodeId, BlockId> begins;
    std::unordered_set<BlockId> blocks;
    for (const auto &block : function.blocks) {
        blocks.insert(block.id);
        predecessors[block.id];
        successors[block.id];
        for (const auto &instruction : block.instructions)
            if (instruction.opcode == MirOpcode::HandleBegin && instruction.handler_scope)
                begins.emplace(*instruction.handler_scope, block.id);
    }
    const auto edge = [&](BlockId from, BlockId to) {
        if (!blocks.contains(to))
            return;
        if (std::ranges::find(successors[from], to) == successors[from].end()) {
            successors[from].push_back(to);
            predecessors[to].push_back(from);
        }
    };
    for (const auto &block : function.blocks) {
        if (block.terminator)
            for (const auto &successor : block.terminator->successors)
                edge(block.id, successor.target);
        for (const auto &instruction : block.instructions)
            for (const auto &clause : instruction.catch_clauses)
                edge(block.id, clause.target);
        if (function.unwind_entry)
            for (const auto &instruction : block.instructions)
                if (instruction.opcode == MirOpcode::Call
                    || instruction.opcode == MirOpcode::Perform
                    || instruction.opcode == MirOpcode::Resume)
                    edge(block.id, *function.unwind_entry);
        if (block.terminator && block.terminator->kind == MirTerminatorKind::Unwind)
            for (const auto &end : function.blocks)
                for (const auto &instruction : end.instructions)
                    if (instruction.opcode == MirOpcode::HandleEnd)
                        edge(block.id, end.id);
        for (const auto &instruction : block.instructions)
            if (instruction.opcode == MirOpcode::HandleEnd && instruction.handler_scope)
                if (const auto begin = begins.find(*instruction.handler_scope);
                    begin != begins.end())
                    edge(begin->second, block.id);
    }
    reachable = reachable_from(0);
    for (const auto &block : function.blocks)
        dominators[block.id] = block.id == 0 || !reachable.contains(block.id)
            ? std::unordered_set<BlockId> { block.id }
            : reachable;
    bool changed = true;
    while (changed) {
        changed = false;
        for (const auto &block : function.blocks) {
            if (block.id == 0 || !reachable.contains(block.id))
                continue;
            auto next = reachable;
            for (const auto predecessor : predecessors[block.id]) {
                if (!reachable.contains(predecessor))
                    continue;
                const auto &previous = dominators.at(predecessor);
                std::erase_if(next, [&](BlockId id) { return !previous.contains(id); });
            }
            next.insert(block.id);
            if (next != dominators.at(block.id)) {
                dominators[block.id] = std::move(next);
                changed = true;
            }
        }
    }
}

std::unordered_set<BlockId> MirControlFlow::reachable_from(BlockId start) const
{
    std::unordered_set<BlockId> result;
    std::vector<BlockId> pending { start };
    while (!pending.empty()) {
        const auto id = pending.back();
        pending.pop_back();
        if (!successors.contains(id) || !result.insert(id).second)
            continue;
        for (const auto target : successors.at(id))
            pending.push_back(target);
    }
    return result;
}

} // namespace ryo::compiler
