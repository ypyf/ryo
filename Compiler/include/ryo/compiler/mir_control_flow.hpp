#pragma once

#include <ryo/compiler/ir.hpp>

#include <unordered_map>
#include <unordered_set>

namespace ryo::compiler {

// Analysis edges include handler completion from the matching HandleBegin.
// Terminator edges remain the ordinary execution paths, including the path
// supplying a HandleEnd's normal-result operand.
class MirControlFlow {
public:
    explicit MirControlFlow(const MirFunction &function);
    [[nodiscard]] std::unordered_set<BlockId> reachable_from(BlockId start) const;

    std::unordered_map<BlockId, std::vector<BlockId>> predecessors;
    std::unordered_map<BlockId, std::vector<BlockId>> successors;
    std::unordered_map<BlockId, std::unordered_set<BlockId>> dominators;
    std::unordered_set<BlockId> reachable;
};

} // namespace ryo::compiler
