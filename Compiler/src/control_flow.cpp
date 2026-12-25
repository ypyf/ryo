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
    if (!blocks.contains(0))
        return;
    // Cooper's immediate-dominator algorithm works in reverse postorder and
    // stores one parent per block instead of a set of every dominator.
    std::vector<BlockId> order;
    std::vector<std::pair<BlockId, std::size_t>> pending { { 0, 0 } };
    reachable.insert(0);
    while (!pending.empty()) {
        auto &[id, next] = pending.back();
        if (next == successors.at(id).size()) {
            order.push_back(id);
            pending.pop_back();
        } else {
            const auto target = successors.at(id)[next++];
            if (reachable.insert(target).second)
                pending.emplace_back(target, 0);
        }
    }
    std::ranges::reverse(order);
    std::unordered_map<BlockId, std::size_t> indices;
    for (std::size_t index = 0; index < order.size(); ++index)
        indices.emplace(order[index], index);
    const auto unknown = order.size();
    std::vector<std::size_t> parents(order.size(), unknown);
    parents[0] = 0;
    const auto intersect = [&](std::size_t left, std::size_t right) {
        while (left != right) {
            if (left > right)
                left = parents[left];
            else
                right = parents[right];
        }
        return left;
    };
    bool changed = true;
    while (changed) {
        changed = false;
        for (std::size_t index = 1; index < order.size(); ++index) {
            auto parent = unknown;
            for (const auto predecessor : predecessors.at(order[index])) {
                const auto found = indices.find(predecessor);
                if (found == indices.end() || parents[found->second] == unknown)
                    continue;
                parent = parent == unknown ? found->second : intersect(parent, found->second);
            }
            if (parent != parents[index]) {
                parents[index] = parent;
                changed = true;
            }
        }
    }
    std::vector<std::vector<std::size_t>> children(order.size());
    for (std::size_t index = 1; index < order.size(); ++index)
        children[parents[index]].push_back(index);
    // Tree intervals make each dominance query constant-time. Unreachable
    // blocks retain the existing convention of dominating only themselves.
    std::size_t position = 0;
    std::vector<std::pair<std::size_t, std::size_t>> tree_pending { { 0, 0 } };
    dominance_intervals_[order[0]].first = position++;
    while (!tree_pending.empty()) {
        auto &[index, next] = tree_pending.back();
        if (next == children[index].size()) {
            dominance_intervals_[order[index]].second = position;
            tree_pending.pop_back();
        } else {
            const auto child = children[index][next++];
            dominance_intervals_[order[child]].first = position++;
            tree_pending.emplace_back(child, 0);
        }
    }
}

bool MirControlFlow::dominates(BlockId definition, BlockId use) const
{
    if (definition == use)
        return successors.contains(definition);
    const auto parent = dominance_intervals_.find(definition);
    const auto child = dominance_intervals_.find(use);
    return parent != dominance_intervals_.end() && child != dominance_intervals_.end()
        && parent->second.first <= child->second.first
        && child->second.second <= parent->second.second;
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
