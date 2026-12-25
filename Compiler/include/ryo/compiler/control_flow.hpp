#pragma once

#include <ryo/compiler/ir.hpp>

#include <cstddef>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace ryo::compiler {

// Analysis edges include handler completion and local catch clause entry.
// Terminator edges remain the ordinary execution paths, including the path
// supplying a HandleEnd's normal-result operand.
class MirControlFlow {
public:
    explicit MirControlFlow(const MirFunction &function);
    [[nodiscard]] std::unordered_set<BlockId> reachable_from(BlockId start) const;
    [[nodiscard]] bool dominates(BlockId definition, BlockId use) const;

    std::unordered_map<BlockId, std::vector<BlockId>> predecessors;
    std::unordered_map<BlockId, std::vector<BlockId>> successors;
    std::unordered_set<BlockId> reachable;

private:
    std::unordered_map<BlockId, std::pair<std::size_t, std::size_t>> dominance_intervals_;
};

// Both MIR construction and error lowering use the same cleanup protocol.
// Callers own instruction allocation, dynamic dispatch, and panic propagation.
struct MirCleanupLowering {
    template<class Builder, class Action, class Panic>
    static void emit(Builder &builder, const MirCleanup &cleanup, TypeId boolean, SourceSpan span,
        bool unwinding, Action &&action, Panic &&panic)
    {
        if (builder.cleanup_block().terminator)
            return;
        const auto pending = builder.cleanup_instruction(
            { .opcode = unwinding ? MirOpcode::CleanupTest : MirOpcode::Read,
                .type = boolean,
                .slots = { cleanup.pending } },
            true);
        const auto run = builder.new_block();
        const auto next = builder.new_block();
        auto yes = builder.edge(run);
        yes.kind = MirEdgeKind::True;
        auto no = builder.edge(next);
        no.kind = MirEdgeKind::False;
        builder.cleanup_block().terminator = MirTerminator { MirTerminatorKind::ConditionalBranch,
            { pending }, { yes, no }, span };
        builder.current_ = run;

        builder.cleanup_instruction(
            { .opcode = MirOpcode::CleanupEnter, .type = boolean, .slots = { cleanup.pending } },
            false);
        const auto value = builder.cleanup_instruction(
            { .opcode = MirOpcode::Constant, .type = boolean, .text = "false" }, true);
        builder.cleanup_instruction({ .opcode = MirOpcode::Initialize,
                                        .destination = cleanup.pending,
                                        .type = boolean,
                                        .operands = { value } },
            false);

        if (cleanup.panic)
            panic();
        else
            action();
        if (!builder.cleanup_block().terminator)
            builder.cleanup_block().terminator
                = MirTerminator { MirTerminatorKind::Branch, { }, { builder.edge(next) }, span };
        builder.current_ = next;
    }
};

} // namespace ryo::compiler
