#include <ryo/compiler/borrow_checker.hpp>

#include <algorithm>
#include <deque>
#include <limits>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace ryo::compiler {
namespace {

using OwnerStates = std::vector<OwnerState>;

[[nodiscard]] bool is_copy_type(const MirProgram &program, TypeId type,
    std::unordered_set<TypeId> &visiting, const MirFunction *function);

[[nodiscard]] bool is_owned(const MirProgram &program, TypeId type_id,
    std::unordered_set<TypeId> &visiting, const MirFunction *function)
{
    if (type_id >= program.types.size() || !visiting.insert(type_id).second) {
        return false;
    }
    const auto &type = program.types[type_id];
    const auto &expression = type.expression;
    auto copy_visiting = visiting;
    if (is_copy_type(program, type_id, copy_visiting, function))
        return false;
    if (expression.kind == TypeExpr::Kind::Pointer
        || expression.kind == TypeExpr::Kind::Borrow
        || expression.kind == TypeExpr::Kind::Unit
        || expression.kind == TypeExpr::Kind::Never
        || expression.kind == TypeExpr::Kind::MutableBorrow) {
        return expression.kind == TypeExpr::Kind::MutableBorrow;
    }
    if (type.declaration_kind == TypeDecl::Kind::Alias
        || type.declaration_kind == TypeDecl::Kind::NewType) {
        return type.underlying.has_value() && is_owned(program, *type.underlying, visiting, function);
    }
    if (type.declaration_kind == TypeDecl::Kind::Enum) {
        for (const auto &variant : type.variants) {
            if (variant.payload.has_value() && is_owned(program, *variant.payload, visiting, function)) {
                return true;
            }
        }
    }
    return true;
}

[[nodiscard]] bool is_copy_type(const MirProgram &program, TypeId type_id,
    std::unordered_set<TypeId> &visiting, const MirFunction *function)
{
    if (type_id >= program.types.size() || !visiting.insert(type_id).second)
        return false;
    const auto &type = program.types[type_id];
    if (function != nullptr && type.expression.kind == TypeExpr::Kind::Named) {
        const auto parameter = std::find(function->type_parameters.begin(),
            function->type_parameters.end(), type.expression.name);
        if (parameter != function->type_parameters.end()) {
            const auto index = static_cast<std::size_t>(parameter - function->type_parameters.begin());
            return index < function->type_parameter_constraints.size()
                && function->type_parameter_constraints[index].has_value()
                && function->type_parameter_constraints[index]->kind == TypeExpr::Kind::Named
                && function->type_parameter_constraints[index]->name == "Copy";
        }
    }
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
    if (type.declaration_kind == TypeDecl::Kind::Alias
        || type.declaration_kind == TypeDecl::Kind::NewType) {
        if (type.declaration_kind == TypeDecl::Kind::NewType && !type.has_copy_marker) {
            return false;
        }
        return !type.underlying.has_value()
            || is_copy_type(program, *type.underlying, visiting, function);
    }
    if (!type.has_copy_marker)
        return false;
    if (type.declaration_kind == TypeDecl::Kind::Struct) {
        return std::all_of(type.fields.begin(), type.fields.end(),
            [&](const MirField &field) {
                auto nested = visiting;
                return is_copy_type(program, field.type, nested, function);
            });
    }
    if (type.declaration_kind == TypeDecl::Kind::Enum) {
        return std::all_of(type.variants.begin(), type.variants.end(),
            [&](const MirVariant &variant) {
                return !variant.payload.has_value()
                    || [&] {
                           auto nested = visiting;
                           return is_copy_type(program, *variant.payload, nested, function);
                       }();
            });
    }
    return false;
}

[[nodiscard]] bool is_heap_owned(const MirProgram &program, TypeId type_id,
    std::unordered_set<TypeId> &visiting, const MirFunction *function)
{
    if (type_id >= program.types.size() || !visiting.insert(type_id).second)
        return false;
    const auto &type = program.types[type_id];
    const auto &expression = type.expression;
    if (expression.kind != TypeExpr::Kind::Named)
        return false;
    auto copy_visiting = visiting;
    if (is_copy_type(program, type_id, copy_visiting, function))
        return false;
    if (type.underlying.has_value())
        return is_heap_owned(program, *type.underlying, visiting, function);
    return true;
}

[[nodiscard]] const MirBlock *find_block(const MirFunction &function, BlockId id)
{
    const auto found = std::find_if(function.blocks.begin(), function.blocks.end(),
        [id](const MirBlock &block) { return block.id == id; });
    return found == function.blocks.end() ? nullptr : &*found;
}

} // namespace

void BorrowChecker::report(FunctionId function, BlockId block, SourceSpan span,
    std::string message)
{
    const auto duplicate = std::find_if(diagnostics_.begin(), diagnostics_.end(),
        [&](const BorrowDiagnostic &diagnostic) {
            return diagnostic.function == function && diagnostic.block == block
                && diagnostic.span.begin_offset == span.begin_offset
                && diagnostic.message == message;
        });
    if (duplicate == diagnostics_.end()) {
        diagnostics_.push_back({ function, block, span, std::move(message) });
    }
}

bool BorrowChecker::check_function(MirFunction &function)
{
    if (function.blocks.empty() || find_block(function, 0) == nullptr) {
        report(function.id, 0, { }, "MIR function has no entry block");
        return false;
    }

    std::unordered_map<BlockId, std::size_t> block_index;
    for (std::size_t index = 0; index < function.blocks.size(); ++index) {
        block_index.emplace(function.blocks[index].id, index);
    }
    std::unordered_map<BlockId, std::vector<std::pair<BlockId, EdgeId>>> predecessors;
    for (const auto &block : function.blocks) {
        if (!block.terminator.has_value())
            continue;
        for (const auto &edge : block.terminator->successors) {
            predecessors[edge.target].push_back({ block.id, edge.id });
        }
    }
    std::unordered_set<BlockId> reachable_blocks;
    std::vector<BlockId> reachable_worklist { 0 };
    while (!reachable_worklist.empty()) {
        const auto block = reachable_worklist.back();
        reachable_worklist.pop_back();
        if (!reachable_blocks.insert(block).second)
            continue;
        const auto found = find_block(function, block);
        if (found == nullptr || !found->terminator.has_value())
            continue;
        for (const auto &edge : found->terminator->successors) {
            reachable_worklist.push_back(edge.target);
        }
    }
    const auto guard_paths = [&](BlockId target) {
        std::vector<std::vector<EdgeId>> paths;
        const auto walk = [&](BlockId block, std::vector<EdgeId> &reverse,
                              std::unordered_set<BlockId> &visited, const auto &self) -> void {
            if (!reachable_blocks.contains(block))
                return;
            if (block == 0) {
                auto path = reverse;
                std::ranges::reverse(path);
                paths.push_back(std::move(path));
                return;
            }
            if (!visited.insert(block).second)
                return;
            const auto found = predecessors.find(block);
            if (found != predecessors.end()) {
                for (const auto &[previous, edge] : found->second) {
                    reverse.push_back(edge);
                    self(previous, reverse, visited, self);
                    reverse.pop_back();
                }
            }
            visited.erase(block);
        };
        std::vector<EdgeId> reverse;
        std::unordered_set<BlockId> visited;
        walk(target, reverse, visited, walk);
        if (paths.empty())
            paths.push_back({ });
        return paths;
    };
    for (auto &block : function.blocks) {
        for (auto &instruction : block.instructions)
            instruction.drop_before_write = false;
    }

    function.symbolic_type_properties.clear();
    for (std::size_t index = 0; index < function.type_parameters.size(); ++index) {
        MirSymbolicTypeProperties properties;
        if (index < function.type_parameter_constraints.size()
            && function.type_parameter_constraints[index].has_value()) {
            properties.predicate = function.type_parameter_constraints[index];
            const auto &constraint = *function.type_parameter_constraints[index];
            properties.copy = constraint.kind == TypeExpr::Kind::Named
                    && constraint.name == "Copy"
                ? MirPropertyKnowledge::KnownCopy
                : MirPropertyKnowledge::RequiresConstraint;
            if (properties.copy == MirPropertyKnowledge::KnownCopy) {
                properties.drop = MirPropertyKnowledge::KnownNoDrop;
            }
        }
        function.symbolic_type_properties.push_back(std::move(properties));
    }

    std::vector<bool> tracked(function.slots.size(), false);
    OwnerStates initial(function.slots.size(), OwnerState::Uninit);
    const auto root_slot = [&](const MirSlot &slot) -> std::optional<SlotId> {
        const auto found = std::find_if(function.slots.begin(), function.slots.end(),
            [&](const MirSlot &candidate) {
                return candidate.root_kind == slot.root_kind
                    && candidate.root_declaration == slot.root_declaration
                    && candidate.projections.empty();
            });
        if (found == function.slots.end())
            return std::nullopt;
        return found->id;
    };
    const auto slot_name = [&](SlotId slot_id) {
        if (slot_id >= function.slots.size())
            return std::string("<unknown>");
        const auto declaration = function.slots[slot_id].root_declaration;
        const auto found = std::find_if(program_->declarations.begin(), program_->declarations.end(),
            [declaration](const MirDeclaration &item) { return item.id == declaration; });
        return found == program_->declarations.end() ? std::string("<temporary>") : found->name;
    };
    for (const auto &slot : function.slots) {
        if (slot.id >= function.slots.size()) {
            report(function.id, 0, slot.span, "MIR slot identifier is out of range");
            continue;
        }
        const bool raw_projection = std::any_of(slot.projections.begin(), slot.projections.end(),
            [](const LocationProjection &projection) {
                return projection.kind == LocationProjection::Kind::Dereference;
            });
        std::unordered_set<TypeId> visiting;
        tracked[slot.id] = !raw_projection
            && is_owned(*program_, slot.type, visiting, &function);
    }
    for (const auto &slot : function.slots) {
        if (tracked[slot.id] && slot.root_kind == LocationRootKind::Parameter) {
            initial[slot.id] = OwnerState::Live;
        }
    }
    const auto is_prefix = [](const auto &prefix, const auto &path) {
        if (prefix.size() > path.size())
            return false;
        for (std::size_t i = 0; i < prefix.size(); ++i) {
            if (prefix[i].kind != path[i].kind
                || prefix[i].declaration != path[i].declaration)
                return false;
        }
        return true;
    };
    const auto tracked_ancestor = [&](SlotId slot_id) -> std::optional<SlotId> {
        if (slot_id >= function.slots.size())
            return std::nullopt;
        const auto &slot = function.slots[slot_id];
        std::optional<SlotId> result;
        std::size_t depth = 0;
        for (const auto &candidate : function.slots) {
            if (!tracked[candidate.id] || candidate.root_kind != slot.root_kind
                || candidate.root_declaration != slot.root_declaration
                || !is_prefix(candidate.projections, slot.projections))
                continue;
            if (!result.has_value() || candidate.projections.size() > depth) {
                result = candidate.id;
                depth = candidate.projections.size();
            }
        }
        return result;
    };
    const auto set_tree_state = [&](OwnerStates &state, SlotId base, OwnerState value) {
        if (base >= function.slots.size())
            return;
        const auto &slot = function.slots[base];
        for (const auto &candidate : function.slots) {
            if (candidate.id < state.size() && tracked[candidate.id]
                && candidate.root_kind == slot.root_kind
                && candidate.root_declaration == slot.root_declaration
                && is_prefix(slot.projections, candidate.projections)) {
                state[candidate.id] = value;
            }
        }
    };
    const auto borrow_carrier = [&](TypeId type_id, const auto &self,
                                    std::unordered_set<TypeId> &visiting) -> bool {
        if (type_id >= program_->types.size() || !visiting.insert(type_id).second)
            return false;
        const auto &type = program_->types[type_id];
        if (type.expression.kind == TypeExpr::Kind::Borrow
            || type.expression.kind == TypeExpr::Kind::MutableBorrow)
            return true;
        if (type.expression.kind == TypeExpr::Kind::Pointer
            || (type.declaration_kind == TypeDecl::Kind::NewType
                && type.has_copy_marker && !type.underlying.has_value())
            || type.expression.kind == TypeExpr::Kind::Unit
            || type.expression.kind == TypeExpr::Kind::Never)
            return false;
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
    const auto carries_borrow = [&](TypeId type) {
        std::unordered_set<TypeId> visiting;
        return borrow_carrier(type, borrow_carrier, visiting);
    };
    std::unordered_map<ValueId, SlotId> value_destinations;
    for (const auto &block : function.blocks) {
        for (const auto &instruction : block.instructions) {
            if (instruction.result.has_value() && instruction.destination.has_value()) {
                value_destinations.emplace(*instruction.result, *instruction.destination);
            }
        }
    }

    std::vector<std::optional<OwnerStates>> in(function.blocks.size());
    std::vector<std::optional<OwnerStates>> out(function.blocks.size());
    in[block_index.at(0)] = initial;
    std::deque<std::size_t> worklist { block_index.at(0) };
    std::vector<bool> queued(function.blocks.size(), false);
    queued[block_index.at(0)] = true;
    std::unordered_map<EdgeId, OwnerStates> edge_states;

    while (!worklist.empty()) {
        const auto index = worklist.front();
        worklist.pop_front();
        queued[index] = false;
        auto &block = function.blocks[index];
        auto state = *in[index];

        for (auto &instruction : block.instructions) {
            const auto get_slot = [&](std::size_t i) -> std::optional<SlotId> {
                if (i >= instruction.slots.size()
                    || instruction.slots[i] >= function.slots.size()) {
                    return std::nullopt;
                }
                return instruction.slots[i];
            };
            const auto validate_live = [&](SlotId slot_id, bool drop = false) {
                if (slot_id >= function.slots.size())
                    return;
                const auto owner = tracked_ancestor(slot_id);
                if (!owner.has_value() || state[*owner] == OwnerState::Live)
                    return;
                const auto state_name = state[*owner] == OwnerState::Moved ? "moved"
                    : state[*owner] == OwnerState::Dropped                 ? "dropped"
                                                                           : "uninitialized";
                const auto action = drop ? "cannot drop" : "use of";
                report(function.id, block.id, instruction.span,
                    std::string(action) + " " + state_name + " value `" + slot_name(*owner) + "`");
            };
            if (instruction.opcode != MirOpcode::Initialize
                && instruction.opcode != MirOpcode::Assign) {
                for (const auto slot : instruction.slots)
                    validate_live(slot,
                        instruction.opcode == MirOpcode::Drop);
            }
            if (instruction.opcode == MirOpcode::Move) {
                const auto source = get_slot(0);
                if (source.has_value()) {
                    const auto owner = root_slot(function.slots[*source]);
                    if (!function.slots[*source].projections.empty()) {
                        report(function.id, block.id, instruction.span,
                            "partial moves are not allowed");
                    } else if (owner.has_value() && tracked[*owner]) {
                        set_tree_state(state, *owner, OwnerState::Moved);
                    }
                    if (instruction.destination.has_value()
                        && *instruction.destination < tracked.size()
                        && tracked[*instruction.destination]) {
                        set_tree_state(state, *instruction.destination, OwnerState::Live);
                    }
                }
            } else if (instruction.opcode == MirOpcode::Read) {
                const auto source = get_slot(0);
                if (source.has_value())
                    validate_live(*source);
            } else if (instruction.opcode == MirOpcode::Initialize) {
                if (!instruction.slots.empty()) {
                    const auto source = instruction.slots.front();
                    if (source < tracked.size() && tracked[source]
                        && (!instruction.destination.has_value()
                            || source != *instruction.destination)) {
                        set_tree_state(state, source, OwnerState::Moved);
                    }
                }
                if (instruction.destination.has_value()
                    && *instruction.destination < tracked.size()
                    && tracked[*instruction.destination]) {
                    set_tree_state(state, *instruction.destination, OwnerState::Live);
                }
            } else if (instruction.opcode == MirOpcode::Assign) {
                const auto destination = instruction.destination;
                if (destination.has_value() && *destination < function.slots.size()
                    && !function.slots[*destination].projections.empty()) {
                    const auto root = root_slot(function.slots[*destination]);
                    if (root.has_value() && state[*root] != OwnerState::Live) {
                        validate_live(*root);
                    }
                }
                if (instruction.slots.size() > 1) {
                    const auto source = instruction.slots[1];
                    if (source < tracked.size() && tracked[source]
                        && (!destination.has_value() || source != *destination)) {
                        set_tree_state(state, source, OwnerState::Moved);
                    }
                }
                if (destination.has_value() && *destination < tracked.size()
                    && tracked[*destination]) {
                    const bool field = !function.slots[*destination].projections.empty();
                    if (state[*destination] == OwnerState::Dropped && !field) {
                        report(function.id, block.id, instruction.span,
                            "cannot assign a dropped Owned value");
                    } else if (state[*destination] == OwnerState::Live) {
                        instruction.drop_before_write = true;
                    }
                    set_tree_state(state, *destination, OwnerState::Live);
                }
            } else if (instruction.opcode == MirOpcode::Drop
                || instruction.opcode == MirOpcode::Release) {
                const auto target = get_slot(0);
                if (target.has_value()) {
                    if (tracked[*target])
                        set_tree_state(state, *target, OwnerState::Dropped);
                }
            } else if (instruction.opcode == MirOpcode::ConstructStruct
                || instruction.opcode == MirOpcode::ConstructEnum
                || instruction.opcode == MirOpcode::Allocate
                || instruction.opcode == MirOpcode::Call
                || instruction.opcode == MirOpcode::Print) {
                if (instruction.destination.has_value()
                    && *instruction.destination < tracked.size()
                    && tracked[*instruction.destination]) {
                    set_tree_state(state, *instruction.destination, OwnerState::Live);
                }
            }

            const bool consumes_operands = instruction.opcode == MirOpcode::Initialize
                || instruction.opcode == MirOpcode::Assign
                || instruction.opcode == MirOpcode::Call
                || instruction.opcode == MirOpcode::Allocate
                || instruction.opcode == MirOpcode::ConstructStruct
                || instruction.opcode == MirOpcode::ConstructEnum;
            if (consumes_operands) {
                for (const auto operand : instruction.operands) {
                    const auto slot = value_destinations.find(operand);
                    if (slot != value_destinations.end() && slot->second < tracked.size()
                        && tracked[slot->second]) {
                        set_tree_state(state, slot->second, OwnerState::Moved);
                    }
                }
            }
        }

        if (block.terminator.has_value()
            && block.terminator->kind == MirTerminatorKind::Return) {
            for (const auto operand : block.terminator->operands) {
                const auto slot = value_destinations.find(operand);
                if (slot != value_destinations.end() && slot->second < tracked.size()
                    && tracked[slot->second])
                    set_tree_state(state, slot->second, OwnerState::Moved);
            }
        }

        out[index] = state;
        if (!block.terminator.has_value()) {
            continue;
        }
        for (auto &edge : block.terminator->successors) {
            const auto target_it = block_index.find(edge.target);
            if (target_it == block_index.end()) {
                continue;
            }
            auto edge_state = state;
            const auto *target = find_block(function, edge.target);
            if (target != nullptr) {
                for (const auto &slot : function.slots) {
                    if (slot.id < edge_state.size() && tracked[slot.id]
                        && slot.scope_depth > target->scope_depth
                        && edge_state[slot.id] == OwnerState::Live) {
                        edge_state[slot.id] = OwnerState::Dropped;
                    }
                }
            }
            edge.owner_states.clear();
            for (const auto &slot : function.slots) {
                if (slot.id < tracked.size() && tracked[slot.id]) {
                    edge.owner_states.push_back({ edge.target, slot.id, edge_state[slot.id] });
                }
            }
            edge_states.insert_or_assign(edge.id, edge_state);
            const auto successor = target_it->second;
            bool changed = false;
            if (!in[successor].has_value()) {
                in[successor] = edge_state;
                changed = true;
            } else {
                auto merged = *in[successor];
                const auto depth = function.blocks[successor].scope_depth;
                for (const auto &slot : function.slots) {
                    if (!tracked[slot.id] || slot.scope_depth > depth) {
                        continue;
                    }
                    if (merged[slot.id] != edge_state[slot.id]) {
                        const bool both_consumed = (merged[slot.id] == OwnerState::Moved
                                                       && edge_state[slot.id] == OwnerState::Dropped)
                            || (merged[slot.id] == OwnerState::Dropped
                                && edge_state[slot.id] == OwnerState::Moved);
                        const bool ordinary_merge = edge.kind != MirEdgeKind::LoopBack
                            && edge.kind != MirEdgeKind::Continue;
                        const bool merged_consumed = merged[slot.id] == OwnerState::Moved
                            || merged[slot.id] == OwnerState::Dropped;
                        const bool incoming_consumed = edge_state[slot.id] == OwnerState::Moved
                            || edge_state[slot.id] == OwnerState::Dropped;
                        const bool one_consumed = ordinary_merge
                            && ((merged_consumed && edge_state[slot.id] == OwnerState::Live)
                                || (merged[slot.id] == OwnerState::Live && incoming_consumed));
                        if (both_consumed || one_consumed) {
                            merged[slot.id] = OwnerState::Moved;
                            continue;
                        }
                        const auto message = edge.kind == MirEdgeKind::LoopBack
                                || edge.kind == MirEdgeKind::Continue
                            ? "Owner state differs across a `while` back edge"
                            : "Owner state differs between `if` branches";
                        report(function.id, edge.target, edge.span, message);
                        if (edge.kind != MirEdgeKind::LoopBack
                            && edge.kind != MirEdgeKind::Continue) {
                            merged[slot.id] = OwnerState::Moved;
                        }
                    }
                }
                if (merged != *in[successor]) {
                    in[successor] = std::move(merged);
                    changed = true;
                }
            }
            if (changed && !queued[successor]) {
                worklist.push_back(successor);
                queued[successor] = true;
            }
        }
    }

    for (std::size_t index = 0; index < function.blocks.size(); ++index) {
        auto &mir_block = function.blocks[index];
        mir_block.owner_states.clear();
        mir_block.owner_exit_states.clear();
        if (in[index].has_value()) {
            for (const auto &slot : function.slots) {
                if (slot.id < tracked.size() && tracked[slot.id]) {
                    mir_block.owner_states.push_back({ mir_block.id, slot.id,
                        (*in[index])[slot.id] });
                }
            }
        }
        if (out[index].has_value()) {
            for (const auto &slot : function.slots) {
                if (slot.id < tracked.size() && tracked[slot.id]) {
                    mir_block.owner_exit_states.push_back({ mir_block.id, slot.id,
                        (*out[index])[slot.id] });
                }
            }
        }
    }

    std::vector<bool> borrow_slot(function.slots.size(), false);
    for (const auto &slot : function.slots) {
        borrow_slot[slot.id] = carries_borrow(slot.type);
    }
    const auto carrier_slot = [&](SlotId slot) -> std::optional<SlotId> {
        if (slot >= function.slots.size())
            return std::nullopt;
        const auto root = root_slot(function.slots[slot]);
        if (root.has_value() && borrow_slot[*root])
            return root;
        return borrow_slot[slot] ? std::optional<SlotId> { slot } : std::nullopt;
    };

    using SlotSet = std::set<SlotId>;
    std::vector<SlotSet> use(function.blocks.size()), def(function.blocks.size());
    for (std::size_t index = 0; index < function.blocks.size(); ++index) {
        const auto &block = function.blocks[index];
        for (const auto &instruction : block.instructions) {
            for (const auto slot : instruction.slots) {
                if (instruction.opcode == MirOpcode::Assign
                    && instruction.destination == slot)
                    continue;
                if (slot >= borrow_slot.size())
                    continue;
                const auto root = root_slot(function.slots[slot]);
                for (const auto slot : { std::optional<SlotId> { slot }, root }) {
                    if (slot.has_value() && *slot < borrow_slot.size() && borrow_slot[*slot]
                        && !def[index].contains(*slot))
                        use[index].insert(*slot);
                }
            }
            if (instruction.destination.has_value()
                && *instruction.destination < borrow_slot.size()) {
                if (const auto slot = carrier_slot(*instruction.destination))
                    def[index].insert(*slot);
            }
            if (instruction.opcode == MirOpcode::Move && !instruction.slots.empty()
                && instruction.slots.front() < borrow_slot.size()) {
                if (const auto slot = carrier_slot(instruction.slots.front()))
                    def[index].insert(*slot);
            }
        }
    }
    std::vector<SlotSet> live_in(function.blocks.size()), live_out(function.blocks.size());
    bool liveness_changed = true;
    while (liveness_changed) {
        liveness_changed = false;
        for (std::size_t reverse = function.blocks.size(); reverse > 0; --reverse) {
            const auto index = reverse - 1;
            SlotSet next_out;
            if (function.blocks[index].terminator.has_value()) {
                for (const auto &edge : function.blocks[index].terminator->successors) {
                    const auto found = block_index.find(edge.target);
                    if (found != block_index.end()) {
                        next_out.insert(live_in[found->second].begin(), live_in[found->second].end());
                    }
                }
            }
            SlotSet next_in = use[index];
            for (const auto slot : next_out) {
                if (!def[index].contains(slot))
                    next_in.insert(slot);
            }
            if (next_in != live_in[index] || next_out != live_out[index]) {
                live_in[index] = std::move(next_in);
                live_out[index] = std::move(next_out);
                liveness_changed = true;
            }
        }
    }

    using LoanSet = std::set<ValueId>;
    using LoanState = std::vector<LoanSet>;
    struct SlotPath {
        LocationRootKind root_kind = LocationRootKind::Local;
        DeclarationId root_declaration = 0;
        std::vector<LocationProjection> projections;
    };
    struct LoanInfo {
        std::vector<SlotPath> sources;
        bool mutable_ = false;
    };
    std::unordered_map<ValueId, LoanInfo> loan_info;
    const auto path_for_slot = [&](SlotId slot) {
        const auto &source = function.slots[slot];
        return SlotPath { source.root_kind, source.root_declaration, source.projections };
    };
    const auto source_paths_for = [&](SlotId slot, const LoanState &state) {
        std::vector<SlotPath> paths;
        if (slot >= function.slots.size())
            return paths;
        const auto carrier = carrier_slot(slot);
        if (carrier.has_value() && !state[*carrier].empty()) {
            for (const auto origin : state[*carrier]) {
                const auto found = loan_info.find(origin);
                if (found == loan_info.end())
                    continue;
                for (auto path : found->second.sources) {
                    const auto &projections = function.slots[slot].projections;
                    path.projections.insert(path.projections.end(), projections.begin(),
                        projections.end());
                    paths.push_back(std::move(path));
                }
            }
        }
        if (paths.empty())
            paths.push_back(path_for_slot(slot));
        return paths;
    };
    std::unordered_map<ValueId, LoanSet> value_loans;
    std::unordered_map<ValueId, std::vector<SlotPath>> value_paths;
    const auto projection_matches = [](const std::vector<LocationProjection> &actual,
                                        const std::vector<LocationProjection> &required) {
        if (required.empty())
            return true;
        if (actual.size() < required.size())
            return false;
        const auto offset = static_cast<std::ptrdiff_t>(actual.size() - required.size());
        return std::equal(required.begin(), required.end(), actual.begin() + offset);
    };
    std::vector<std::optional<LoanState>> loan_in(function.blocks.size());
    loan_in[block_index.at(0)] = LoanState(function.slots.size());
    ValueId external_loan = std::numeric_limits<ValueId>::max();
    for (std::size_t parameter_index = 0;
        parameter_index < function.parameter_slots.size(); ++parameter_index) {
        const auto slot = function.parameter_slots[parameter_index];
        if (slot >= function.slots.size() || function.slots[slot].type >= program_->types.size()) {
            continue;
        }
        const auto kind = program_->types[function.slots[slot].type].expression.kind;
        if (kind != TypeExpr::Kind::Borrow && kind != TypeExpr::Kind::MutableBorrow)
            continue;
        const auto id = external_loan--;
        loan_info.emplace(id, LoanInfo { { path_for_slot(slot) }, kind == TypeExpr::Kind::MutableBorrow });
        value_paths[id] = { path_for_slot(slot) };
        (*loan_in[block_index.at(0)])[slot].insert(id);
    }
    std::deque<std::size_t> loan_worklist { block_index.at(0) };
    std::vector<bool> loan_queued(function.blocks.size(), false);
    loan_queued[block_index.at(0)] = true;
    while (!loan_worklist.empty()) {
        const auto index = loan_worklist.front();
        loan_worklist.pop_front();
        loan_queued[index] = false;
        auto state = *loan_in[index];
        for (const auto &instruction : function.blocks[index].instructions) {
            LoanSet origins;
            if (instruction.opcode == MirOpcode::Call) {
                if (instruction.callee.has_value()) {
                    const auto summary = dependency_summaries_.find(*instruction.callee);
                    if (summary != dependency_summaries_.end()) {
                        for (const auto &entry : summary->second) {
                            for (const auto &source : entry.sources) {
                                if (source.parameter >= instruction.operands.size())
                                    continue;
                                const auto found = value_loans.find(
                                    instruction.operands[source.parameter]);
                                if (found != value_loans.end()) {
                                    for (const auto origin : found->second) {
                                        const auto info = loan_info.find(origin);
                                        if (info == loan_info.end() || std::any_of(info->second.sources.begin(), info->second.sources.end(), [&](const auto &path) {
                                                return projection_matches(path.projections,
                                                    source.projections);
                                            })) {
                                            origins.insert(origin);
                                        }
                                    }
                                    const auto paths = value_paths.find(
                                        instruction.operands[source.parameter]);
                                    if (instruction.result.has_value() && paths != value_paths.end()) {
                                        auto &result_paths = value_paths[*instruction.result];
                                        for (auto path : paths->second) {
                                            if (projection_matches(path.projections,
                                                    source.projections)) {
                                                result_paths.push_back(std::move(path));
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            } else if (instruction.opcode != MirOpcode::Print) {
                for (const auto operand : instruction.operands) {
                    const auto found = value_loans.find(operand);
                    if (found != value_loans.end()) {
                        origins.insert(found->second.begin(), found->second.end());
                    }
                }
            }
            if ((instruction.opcode == MirOpcode::BorrowShared
                    || instruction.opcode == MirOpcode::BorrowMutable
                    || instruction.opcode == MirOpcode::ReborrowShared
                    || instruction.opcode == MirOpcode::ReborrowMutable)
                && instruction.result.has_value() && !instruction.slots.empty()) {
                const auto id = *instruction.result;
                loan_info.insert_or_assign(id, LoanInfo { source_paths_for(instruction.slots.front(), state), instruction.opcode == MirOpcode::BorrowMutable || instruction.opcode == MirOpcode::ReborrowMutable });
                value_paths[id] = loan_info[id].sources;
                origins.insert(id);
            } else if ((instruction.opcode == MirOpcode::Read
                           || instruction.opcode == MirOpcode::Copy
                           || instruction.opcode == MirOpcode::Move)
                && instruction.result.has_value() && !instruction.slots.empty()) {
                const auto source = instruction.slots.front();
                if (const auto slot = carrier_slot(source)) {
                    origins.insert(state[*slot].begin(), state[*slot].end());
                    if (instruction.result.has_value()) {
                        value_paths[*instruction.result] = source_paths_for(source, state);
                    }
                }
            }
            if (instruction.result.has_value()) {
                auto &known = value_loans[*instruction.result];
                known.insert(origins.begin(), origins.end());
                if (!value_paths.contains(*instruction.result)) {
                    for (const auto operand : instruction.operands) {
                        const auto found = value_paths.find(operand);
                        if (found != value_paths.end()) {
                            value_paths[*instruction.result] = found->second;
                            break;
                        }
                    }
                }
            }
            if ((instruction.opcode == MirOpcode::Initialize
                    || instruction.opcode == MirOpcode::Assign)
                && instruction.destination.has_value()
                && *instruction.destination < state.size()) {
                if (const auto slot = carrier_slot(*instruction.destination)) {
                    state[*slot] = std::move(origins);
                }
            }
            if (instruction.opcode == MirOpcode::Move && !instruction.slots.empty()
                && instruction.slots.front() < state.size()) {
                if (const auto slot = carrier_slot(instruction.slots.front())) {
                    state[*slot].clear();
                }
            }
        }
        if (!function.blocks[index].terminator.has_value())
            continue;
        for (const auto &edge : function.blocks[index].terminator->successors) {
            const auto found = block_index.find(edge.target);
            if (found == block_index.end())
                continue;
            const auto successor = found->second;
            bool changed = false;
            if (!loan_in[successor].has_value()) {
                loan_in[successor] = state;
                changed = true;
            } else {
                for (std::size_t slot = 0; slot < state.size(); ++slot) {
                    const auto before = (*loan_in[successor])[slot].size();
                    (*loan_in[successor])[slot].insert(state[slot].begin(), state[slot].end());
                    changed = changed || before != (*loan_in[successor])[slot].size();
                }
            }
            if (changed && !loan_queued[successor]) {
                loan_worklist.push_back(successor);
                loan_queued[successor] = true;
            }
        }
    }

    std::vector<MirDependencySummaryEntry> next_summary;
    bool returned_borrow_without_source = false;
    const bool returns_borrow = carries_borrow(function.return_type)
        || (function.return_type < program_->types.size()
            && program_->types[function.return_type].expression.kind == TypeExpr::Kind::Named
            && std::find(function.type_parameters.begin(), function.type_parameters.end(),
                   program_->types[function.return_type].expression.name)
                != function.type_parameters.end());
    const auto source_slot_for_value = [&](ValueId value) -> std::optional<SlotId> {
        for (const auto &candidate_block : function.blocks) {
            for (const auto &candidate : candidate_block.instructions) {
                if (candidate.result == value && !candidate.slots.empty()) {
                    return candidate.slots.front();
                }
            }
        }
        return std::nullopt;
    };
    for (const auto &block : function.blocks) {
        if (!block.terminator.has_value()
            || block.terminator->kind != MirTerminatorKind::Return)
            continue;
        for (const auto value : block.terminator->operands) {
            if (!returns_borrow)
                continue;
            const auto origins = value_loans.find(value);
            if (origins == value_loans.end() || origins->second.empty()) {
                // A symbolic type parameter can be instantiated with a Borrow
                // type. Preserve a direct parameter transfer in the generic
                // summary so a concrete caller can substitute its loan set.
                const auto source_slot = source_slot_for_value(value);
                if (source_slot.has_value() && *source_slot < function.slots.size()) {
                    const auto &slot = function.slots[*source_slot];
                    const auto root = std::find_if(function.slots.begin(), function.slots.end(),
                        [&](const MirSlot &candidate) {
                            return candidate.root_kind == slot.root_kind
                                && candidate.root_declaration == slot.root_declaration
                                && candidate.projections.empty();
                        });
                    const auto parameter = root == function.slots.end()
                        ? function.parameter_slots.end()
                        : std::find(function.parameter_slots.begin(),
                              function.parameter_slots.end(), root->id);
                    const bool symbolic_parameter = root != function.slots.end()
                        && root->type < program_->types.size()
                        && program_->types[root->type].expression.kind == TypeExpr::Kind::Named
                        && std::find(function.type_parameters.begin(),
                               function.type_parameters.end(),
                               program_->types[root->type].expression.name)
                            != function.type_parameters.end();
                    if (parameter != function.parameter_slots.end() && symbolic_parameter) {
                        for (const auto &guard : guard_paths(block.id)) {
                            MirDependencySummaryEntry entry;
                            entry.result_projections = slot.projections;
                            entry.sources.push_back({ static_cast<std::size_t>(parameter - function.parameter_slots.begin()),
                                slot.projections, guard });
                            if (std::find(next_summary.begin(), next_summary.end(), entry)
                                == next_summary.end()) {
                                next_summary.push_back(std::move(entry));
                            }
                        }
                        continue;
                    }
                }
                returned_borrow_without_source = returned_borrow_without_source
                    || carries_borrow(function.return_type);
                continue;
            }
            for (const auto loan : origins->second) {
                const auto info = loan_info.find(loan);
                if (info == loan_info.end() || info->second.sources.empty()) {
                    returned_borrow_without_source = true;
                    continue;
                }
                const auto paths = value_paths.find(value);
                const auto &sources = paths != value_paths.end() ? paths->second : info->second.sources;
                for (const auto &source : sources) {
                    const auto root = std::find_if(function.slots.begin(), function.slots.end(),
                        [&](const MirSlot &slot) {
                            return slot.root_kind == source.root_kind
                                && slot.root_declaration == source.root_declaration
                                && slot.projections.empty();
                        });
                    const auto parameter = root == function.slots.end()
                        ? function.parameter_slots.end()
                        : std::find(function.parameter_slots.begin(),
                              function.parameter_slots.end(), root->id);
                    const auto source_kind = root != function.slots.end()
                            && root->type < program_->types.size()
                        ? program_->types[root->type].expression.kind
                        : TypeExpr::Kind::Named;
                    if (parameter != function.parameter_slots.end()
                        && (source_kind == TypeExpr::Kind::Borrow
                            || source_kind == TypeExpr::Kind::MutableBorrow)) {
                        const auto parameter_index = static_cast<std::size_t>(parameter
                            - function.parameter_slots.begin());
                        for (const auto &guard : guard_paths(block.id)) {
                            MirDependencySummaryEntry entry;
                            if (const auto returned = source_slot_for_value(value);
                                returned.has_value() && *returned < function.slots.size()) {
                                entry.result_projections = function.slots[*returned].projections;
                            }
                            entry.sources.push_back({ parameter_index, source.projections, guard });
                            if (std::find(next_summary.begin(), next_summary.end(), entry)
                                == next_summary.end()) {
                                next_summary.push_back(std::move(entry));
                            }
                        }
                    } else if (final_pass_) {
                        report(function.id, block.id, block.terminator->span,
                            "returned Borrow depends on a local or Owned parameter");
                    }
                }
            }
        }
    }
    if (final_pass_ && returned_borrow_without_source) {
        report(function.id, 0, { }, "returned Borrow dependency cannot be proven");
    }
    const auto old_summary = dependency_summaries_[function.id];
    const bool summary_changed = old_summary != next_summary;
    dependency_summaries_.insert_or_assign(function.id, std::move(next_summary));
    function.dependency_summary = dependency_summaries_[function.id];

    function.loans.clear();
    function.raw_pointer_facts.clear();
    for (const auto &[value, info] : loan_info) {
        MirLoanFact fact;
        fact.value = value;
        if (!info.sources.empty()) {
            const auto &source = info.sources.front();
            const auto root = std::find_if(function.slots.begin(), function.slots.end(),
                [&](const MirSlot &slot) {
                    return slot.root_kind == source.root_kind
                        && slot.root_declaration == source.root_declaration
                        && slot.projections.empty();
                });
            if (root != function.slots.end())
                fact.source = root->id;
            fact.source_projections = source.projections;
            for (const auto &dependency : info.sources) {
                const auto dependency_root = std::find_if(function.slots.begin(),
                    function.slots.end(), [&](const MirSlot &slot) {
                        return slot.root_kind == dependency.root_kind
                            && slot.root_declaration == dependency.root_declaration
                            && slot.projections.empty();
                    });
                if (dependency_root != function.slots.end()) {
                    fact.dependencies.push_back(dependency_root->id);
                }
            }
        }
        fact.mutable_ = info.mutable_;
        function.loans.push_back(std::move(fact));
    }

    std::vector<std::vector<SlotSet>> live_before(function.blocks.size());
    std::vector<std::vector<SlotSet>> live_after(function.blocks.size());
    for (std::size_t index = 0; index < function.blocks.size(); ++index) {
        const auto count = function.blocks[index].instructions.size();
        live_before[index].resize(count);
        live_after[index].resize(count);
        auto live = live_out[index];
        for (std::size_t reverse = count; reverse > 0; --reverse) {
            const auto instruction_index = reverse - 1;
            live_after[index][instruction_index] = live;
            const auto &instruction = function.blocks[index].instructions[instruction_index];
            if (instruction.destination.has_value()
                && *instruction.destination < borrow_slot.size()
                && borrow_slot[*instruction.destination])
                live.erase(*instruction.destination);
            if (instruction.opcode == MirOpcode::Move && !instruction.slots.empty()
                && instruction.slots.front() < borrow_slot.size()
                && borrow_slot[instruction.slots.front()])
                live.erase(instruction.slots.front());
            for (const auto slot : instruction.slots) {
                if (instruction.opcode == MirOpcode::Assign
                    && instruction.destination == slot)
                    continue;
                if (slot >= borrow_slot.size())
                    continue;
                const auto root = root_slot(function.slots[slot]);
                if (borrow_slot[slot])
                    live.insert(slot);
                if (root.has_value() && borrow_slot[*root])
                    live.insert(*root);
            }
            live_before[index][instruction_index] = live;
        }
    }

    for (auto &fact : function.loans) {
        fact.definition.reset();
        fact.last_use.reset();
        fact.loan_set.clear();
        const auto value = fact.value;
        const auto known = value_loans.find(value);
        if (known != value_loans.end()) {
            fact.loan_set.assign(known->second.begin(), known->second.end());
        }
        for (const auto &block : function.blocks) {
            for (std::size_t instruction_index = 0;
                instruction_index < block.instructions.size(); ++instruction_index) {
                const auto &instruction = block.instructions[instruction_index];
                if (instruction.result == value && !fact.definition.has_value()) {
                    fact.definition = std::pair { block.id, instruction_index };
                }
                if (std::find(instruction.operands.begin(), instruction.operands.end(), value)
                    != instruction.operands.end()) {
                    fact.last_use = std::pair { block.id, instruction_index };
                }
            }
            if (block.terminator.has_value()) {
                const auto &operands = block.terminator->operands;
                if (std::find(operands.begin(), operands.end(), value) != operands.end()) {
                    fact.last_use = std::pair { block.id, block.instructions.size() };
                }
                for (const auto &edge : block.terminator->successors) {
                    if (std::find(edge.arguments.begin(), edge.arguments.end(), value)
                        != edge.arguments.end()) {
                        fact.last_use = std::pair { block.id, block.instructions.size() };
                    }
                }
            }
        }
    }

    const auto overlaps_loan = [&](SlotId slot, const LoanInfo &loan) {
        return std::any_of(loan.sources.begin(), loan.sources.end(), [&](const SlotPath &path) {
            if (slot >= function.slots.size())
                return true;
            const auto access = path_for_slot(slot);
            if (access.root_kind != path.root_kind
                || access.root_declaration != path.root_declaration)
                return false;
            const auto shared = std::min(access.projections.size(), path.projections.size());
            for (std::size_t index = 0; index < shared; ++index) {
                const auto &a = access.projections[index];
                const auto &b = path.projections[index];
                if (a.kind != b.kind)
                    return true;
                if (a.kind == LocationProjection::Kind::EnumPayload)
                    return true;
                if (a.declaration != b.declaration)
                    return false;
            }
            return true;
        });
    };
    const auto loans_overlap = [&](const LoanInfo &left, const LoanInfo &right) {
        return std::any_of(left.sources.begin(), left.sources.end(), [&](const SlotPath &a) {
            return std::any_of(right.sources.begin(), right.sources.end(), [&](const SlotPath &b) {
                if (a.root_kind != b.root_kind || a.root_declaration != b.root_declaration) {
                    return false;
                }
                const auto shared = std::min(a.projections.size(), b.projections.size());
                for (std::size_t index = 0; index < shared; ++index) {
                    const auto &x = a.projections[index];
                    const auto &y = b.projections[index];
                    if (x.kind != y.kind)
                        return true;
                    if (x.kind == LocationProjection::Kind::EnumPayload)
                        return true;
                    if (x.declaration != y.declaration)
                        return false;
                }
                return true;
            });
        });
    };

    std::unordered_map<ValueId, std::optional<SlotId>> raw_value_targets;
    using RawTargets = std::vector<std::optional<SlotId>>;
    std::vector<std::optional<RawTargets>> raw_in(function.blocks.size());
    raw_in[block_index.at(0)] = RawTargets(function.slots.size());
    std::deque<std::size_t> raw_worklist { block_index.at(0) };
    std::vector<bool> raw_queued(function.blocks.size(), false);
    raw_queued[block_index.at(0)] = true;
    while (!raw_worklist.empty()) {
        const auto index = raw_worklist.front();
        raw_worklist.pop_front();
        raw_queued[index] = false;
        auto state = *raw_in[index];
        for (const auto &instruction : function.blocks[index].instructions) {
            if (instruction.opcode == MirOpcode::AddressOf && instruction.result.has_value()
                && !instruction.slots.empty()) {
                raw_value_targets.insert_or_assign(*instruction.result,
                    instruction.slots.front());
            } else if (instruction.result.has_value()
                && (instruction.opcode == MirOpcode::Read
                    || instruction.opcode == MirOpcode::Copy
                    || instruction.opcode == MirOpcode::Move)
                && !instruction.slots.empty()
                && instruction.slots.front() < function.slots.size()) {
                const auto source = instruction.slots.front();
                const auto kind = function.slots[source].type < program_->types.size()
                    ? program_->types[function.slots[source].type].expression.kind
                    : TypeExpr::Kind::Named;
                if (kind == TypeExpr::Kind::Pointer) {
                    raw_value_targets.insert_or_assign(*instruction.result, state[source]);
                }
            }
            if ((instruction.opcode == MirOpcode::Initialize
                    || instruction.opcode == MirOpcode::Assign)
                && instruction.destination.has_value()
                && *instruction.destination < function.slots.size()) {
                const auto destination = *instruction.destination;
                const auto kind = function.slots[destination].type < program_->types.size()
                    ? program_->types[function.slots[destination].type].expression.kind
                    : TypeExpr::Kind::Named;
                if (kind == TypeExpr::Kind::Pointer) {
                    std::optional<SlotId> target;
                    if (!instruction.operands.empty()) {
                        const auto found = raw_value_targets.find(instruction.operands.front());
                        if (found != raw_value_targets.end())
                            target = found->second;
                    }
                    state[destination] = target;
                }
            }
        }
        if (!function.blocks[index].terminator.has_value())
            continue;
        for (const auto &edge : function.blocks[index].terminator->successors) {
            const auto found = block_index.find(edge.target);
            if (found == block_index.end())
                continue;
            const auto successor = found->second;
            bool changed = false;
            if (!raw_in[successor].has_value()) {
                raw_in[successor] = state;
                changed = true;
            } else {
                for (std::size_t slot = 0; slot < state.size(); ++slot) {
                    if ((*raw_in[successor])[slot] != state[slot]
                        && (*raw_in[successor])[slot].has_value()) {
                        (*raw_in[successor])[slot].reset();
                        changed = true;
                    }
                }
            }
            if (changed && !raw_queued[successor]) {
                raw_worklist.push_back(successor);
                raw_queued[successor] = true;
            }
        }
    }

    for (std::size_t index = 0; index < function.blocks.size(); ++index) {
        if (!loan_in[index].has_value())
            continue;
        auto state = *loan_in[index];
        const auto &block = function.blocks[index];
        for (std::size_t instruction_index = 0;
            instruction_index < block.instructions.size(); ++instruction_index) {
            const auto &instruction = block.instructions[instruction_index];
            LoanSet active;
            const auto &live = live_before[index][instruction_index];
            for (const auto slot : live) {
                if (slot < state.size())
                    active.insert(state[slot].begin(), state[slot].end());
            }
            const auto source = instruction.slots.empty()
                ? std::optional<SlotId> { }
                : std::optional<SlotId> { instruction.slots.front() };
            LoanSet through_loans;
            if (source.has_value()) {
                if (const auto slot = carrier_slot(*source)) {
                    through_loans = state[*slot];
                }
            }
            if (check_unsafe_ && (instruction.opcode == MirOpcode::RawRead || instruction.opcode == MirOpcode::RawWrite)) {
                std::optional<SlotId> raw_target;
                if (!instruction.operands.empty()) {
                    const auto found = raw_value_targets.find(instruction.operands.front());
                    if (found != raw_value_targets.end())
                        raw_target = found->second;
                }
                if (!raw_target.has_value() && !instruction.operands.empty()) {
                    std::unordered_set<ValueId> visiting_values;
                    const auto trace_value = [&](ValueId value, const auto &self)
                        -> std::optional<SlotId> {
                        if (!visiting_values.insert(value).second)
                            return std::nullopt;
                        const auto known = raw_value_targets.find(value);
                        if (known != raw_value_targets.end() && known->second.has_value()) {
                            return known->second;
                        }
                        for (const auto &candidate_block : function.blocks) {
                            for (const auto &candidate : candidate_block.instructions) {
                                if (candidate.result != value)
                                    continue;
                                if (candidate.opcode == MirOpcode::AddressOf
                                    && !candidate.slots.empty())
                                    return candidate.slots.front();
                                if ((candidate.opcode == MirOpcode::Read
                                        || candidate.opcode == MirOpcode::Copy
                                        || candidate.opcode == MirOpcode::Move)
                                    && !candidate.slots.empty()) {
                                    const auto pointer_slot = candidate.slots.front();
                                    for (const auto &definition_block : function.blocks) {
                                        for (const auto &definition : definition_block.instructions) {
                                            if ((definition.opcode == MirOpcode::Initialize
                                                    || definition.opcode == MirOpcode::Assign)
                                                && definition.destination == pointer_slot
                                                && !definition.operands.empty()) {
                                                if (auto result = self(definition.operands.front(), self)) {
                                                    return result;
                                                }
                                            }
                                        }
                                    }
                                }
                                for (const auto operand : candidate.operands) {
                                    if (auto result = self(operand, self))
                                        return result;
                                }
                            }
                        }
                        return std::nullopt;
                    };
                    raw_target = trace_value(instruction.operands.front(), trace_value);
                }
                if (!raw_target.has_value()) {
                    function.raw_pointer_facts.push_back({ instruction.operands.empty() ? 0
                                                                                        : instruction.operands.front(),
                        std::nullopt, false,
                        "source cannot be traced", instruction.span });
                    report(function.id, block.id, instruction.span,
                        active.empty()
                            ? "-check-unsafe cannot trace the raw-pointer source"
                            : "-check-unsafe cannot prove raw-pointer access is Borrow-compatible");
                } else {
                    const bool conflicts = std::any_of(active.begin(), active.end(),
                        [&](ValueId loan) {
                            const auto found = loan_info.find(loan);
                            return found != loan_info.end()
                                && overlaps_loan(*raw_target, found->second);
                        });
                    if (conflicts) {
                        function.raw_pointer_facts.push_back({ instruction.operands.front(),
                            raw_target, false, "Borrow conflict", instruction.span });
                        report(function.id, block.id, instruction.span,
                            "-check-unsafe cannot prove raw-pointer access is Borrow-compatible");
                    } else {
                        function.raw_pointer_facts.push_back({ instruction.operands.front(),
                            raw_target, true, "address, validity, layout, alignment, and alias facts proven",
                            instruction.span });
                    }
                }
            }
            if (!check_unsafe_ && (instruction.opcode == MirOpcode::RawRead || instruction.opcode == MirOpcode::RawWrite)) {
                std::optional<SlotId> target;
                if (!instruction.operands.empty()) {
                    const auto found = raw_value_targets.find(instruction.operands.front());
                    if (found != raw_value_targets.end())
                        target = found->second;
                }
                function.raw_pointer_facts.push_back({ instruction.operands.empty() ? 0
                                                                                    : instruction.operands.front(),
                    target, false,
                    "not checked because -check-unsafe is disabled", instruction.span });
            }
            const bool creates_loan = instruction.opcode == MirOpcode::BorrowShared
                || instruction.opcode == MirOpcode::BorrowMutable
                || instruction.opcode == MirOpcode::ReborrowShared
                || instruction.opcode == MirOpcode::ReborrowMutable;
            if (creates_loan && source.has_value()) {
                const bool mutable_ = instruction.opcode == MirOpcode::BorrowMutable
                    || instruction.opcode == MirOpcode::ReborrowMutable;
                const auto created = instruction.result.has_value()
                    ? loan_info.find(*instruction.result)
                    : loan_info.end();
                for (const auto loan : active) {
                    if (through_loans.contains(loan))
                        continue;
                    const auto existing = loan_info.find(loan);
                    if (existing == loan_info.end())
                        continue;
                    const bool overlap = created != loan_info.end()
                        ? loans_overlap(created->second, existing->second)
                        : overlaps_loan(*source, existing->second);
                    if (overlap && (mutable_ || existing->second.mutable_)) {
                        report(function.id, block.id, instruction.span,
                            "Borrow conflicts with an active Borrow");
                        break;
                    }
                }
            } else if (source.has_value()) {
                const bool writes = instruction.opcode == MirOpcode::Move
                    || instruction.opcode == MirOpcode::Drop
                    || instruction.opcode == MirOpcode::Release
                    || instruction.opcode == MirOpcode::Assign
                    || instruction.opcode == MirOpcode::WriteField
                    || instruction.opcode == MirOpcode::RawWrite;
                for (const auto loan : active) {
                    if (through_loans.contains(loan))
                        continue;
                    const auto existing = loan_info.find(loan);
                    if (existing != loan_info.end() && overlaps_loan(*source, existing->second)
                        && (writes || existing->second.mutable_)) {
                        report(function.id, block.id, instruction.span,
                            writes && (instruction.opcode == MirOpcode::Drop || instruction.opcode == MirOpcode::Release)
                                ? "cannot drop a value while a Borrow is active"
                                : writes ? "assignment conflicts with an active Borrow"
                                         : "access conflicts with an active mutable Borrow");
                        break;
                    }
                }
            }

            LoanSet origins;
            if (instruction.opcode == MirOpcode::Call && instruction.callee.has_value()) {
                std::vector<const LoanInfo *> call_loans;
                for (const auto operand : instruction.operands) {
                    const auto found = loan_info.find(operand);
                    if (found != loan_info.end())
                        call_loans.push_back(&found->second);
                }
                for (std::size_t left = 0; left < call_loans.size(); ++left) {
                    for (std::size_t right = left + 1; right < call_loans.size(); ++right) {
                        if (loans_overlap(*call_loans[left], *call_loans[right])
                            && (call_loans[left]->mutable_ || call_loans[right]->mutable_)) {
                            report(function.id, block.id, instruction.span,
                                "call arguments contain conflicting Borrows");
                        }
                    }
                }
                const auto summary = dependency_summaries_.find(*instruction.callee);
                if (summary != dependency_summaries_.end()) {
                    for (const auto &entry : summary->second) {
                        for (const auto &source : entry.sources) {
                            if (source.parameter >= instruction.operands.size())
                                continue;
                            const auto found = value_loans.find(
                                instruction.operands[source.parameter]);
                            if (found != value_loans.end()) {
                                for (const auto origin : found->second) {
                                    const auto info = loan_info.find(origin);
                                    if (info == loan_info.end() || std::any_of(info->second.sources.begin(), info->second.sources.end(), [&](const auto &path) {
                                            return projection_matches(path.projections,
                                                source.projections);
                                        })) {
                                        origins.insert(origin);
                                    }
                                }
                            }
                        }
                    }
                }
            } else {
                for (const auto operand : instruction.operands) {
                    const auto found = value_loans.find(operand);
                    if (found != value_loans.end()) {
                        origins.insert(found->second.begin(), found->second.end());
                    }
                }
            }
            if (creates_loan && instruction.result.has_value())
                origins.insert(*instruction.result);
            if ((instruction.opcode == MirOpcode::Initialize
                    || instruction.opcode == MirOpcode::Assign)
                && instruction.destination.has_value()
                && *instruction.destination < state.size()) {
                if (const auto slot = carrier_slot(*instruction.destination)) {
                    state[*slot] = std::move(origins);
                }
            }
            if (instruction.opcode == MirOpcode::Move && !instruction.slots.empty()
                && instruction.slots.front() < state.size()) {
                if (const auto slot = carrier_slot(instruction.slots.front())) {
                    state[*slot].clear();
                }
            }
            if (instruction.opcode == MirOpcode::Call && origins.size() > 1) {
                for (auto left = origins.begin(); left != origins.end(); ++left) {
                    for (auto right = std::next(left); right != origins.end(); ++right) {
                        const auto a = loan_info.find(*left);
                        const auto b = loan_info.find(*right);
                        if (a != loan_info.end() && b != loan_info.end()
                            && loans_overlap(a->second, b->second)
                            && (a->second.mutable_ || b->second.mutable_)) {
                            report(function.id, block.id, instruction.span,
                                "call arguments contain conflicting Borrows");
                        }
                    }
                }
            }
        }
        if (block.terminator.has_value()) {
            for (const auto &edge : block.terminator->successors) {
                if (edge.kind != MirEdgeKind::LoopBack && edge.kind != MirEdgeKind::Continue)
                    continue;
                const auto target = block_index.find(edge.target);
                if (target == block_index.end())
                    continue;
                for (const auto slot : live_in[target->second]) {
                    if (slot < state.size() && !state[slot].empty()) {
                        report(function.id, block.id, edge.span,
                            "Borrow remains live across a `while` back edge");
                        break;
                    }
                }
            }
        }
    }

    return summary_changed;
}

void BorrowChecker::materialize_cleanup_for_function(MirFunction &function)
{
    std::vector<bool> tracked(function.slots.size(), false);
    for (const auto &slot : function.slots) {
        if (slot.id >= tracked.size())
            continue;
        const bool raw_projection = std::any_of(slot.projections.begin(), slot.projections.end(),
            [](const LocationProjection &projection) {
                return projection.kind == LocationProjection::Kind::Dereference;
            });
        std::unordered_set<TypeId> visiting;
        tracked[slot.id] = !raw_projection
            && is_owned(*program_, slot.type, visiting, &function);
    }
    const auto root_slot = [&](const MirSlot &slot) -> std::optional<SlotId> {
        const auto found = std::find_if(function.slots.begin(), function.slots.end(),
            [&](const MirSlot &candidate) {
                return candidate.root_kind == slot.root_kind
                    && candidate.root_declaration == slot.root_declaration
                    && candidate.projections.empty();
            });
        return found == function.slots.end() ? std::nullopt : std::optional<SlotId> { found->id };
    };
    function.cleanup_blocks.clear();
    for (auto &block : function.blocks) {
        if (block.terminator.has_value()) {
            block.terminator->cleanup_block.reset();
            for (auto &edge : block.terminator->successors)
                edge.cleanup_block.reset();
        }
    }
    std::uint32_t next_cleanup = 0;
    EdgeId next_synthetic_edge = 0;
    for (const auto &block : function.blocks) {
        if (block.terminator.has_value()) {
            for (const auto &edge : block.terminator->successors) {
                next_synthetic_edge = std::max(next_synthetic_edge, edge.id + 1);
            }
        }
    }
    const auto append_cleanup = [&](EdgeId edge_id, MirEdgeKind terminal,
                                    std::optional<BlockId> continuation,
                                    std::uint32_t max_depth, bool all_live,
                                    const OwnerStates &state,
                                    const std::vector<SlotId> &forced_slots) {
        MirCleanupBlock cleanup;
        cleanup.id = next_cleanup++;
        cleanup.source_edge = edge_id;
        cleanup.continuation = continuation;
        cleanup.terminal_kind = terminal;
        const auto drop_function = [&](TypeId type_id, const auto &self,
                                       std::unordered_set<TypeId> &visiting)
            -> std::optional<FunctionId> {
            if (type_id >= program_->types.size() || !visiting.insert(type_id).second) {
                return std::nullopt;
            }
            const auto &type = program_->types[type_id];
            if (type.drop_function.has_value())
                return type.drop_function;
            if (type.underlying.has_value())
                return self(*type.underlying, self, visiting);
            return std::nullopt;
        };
        const auto slot_for_path = [&](const MirSlot &root,
                                       const std::vector<LocationProjection> &path)
            -> std::optional<SlotId> {
            const auto found = std::find_if(function.slots.begin(), function.slots.end(),
                [&](const MirSlot &candidate) {
                    return candidate.root_kind == root.root_kind
                        && candidate.root_declaration == root.root_declaration
                        && candidate.projections.size() == path.size()
                        && std::equal(candidate.projections.begin(), candidate.projections.end(),
                            path.begin(), [](const LocationProjection &a, const LocationProjection &b) {
                                return a.kind == b.kind && a.declaration == b.declaration;
                            });
                });
            return found == function.slots.end() ? std::nullopt
                                                 : std::optional<SlotId> { found->id };
        };
        const auto emit_destroy = [&](SlotId slot_id, const auto &self) -> void {
            if (slot_id >= function.slots.size() || state[slot_id] != OwnerState::Live)
                return;
            const auto &slot = function.slots[slot_id];
            std::unordered_set<TypeId> visiting;
            if (const auto drop = drop_function(slot.type, drop_function, visiting)) {
                cleanup.actions.push_back({ MirCleanupAction::Kind::InvokeUserDrop,
                    slot_id, drop, slot.span });
            }
            const auto type = std::find_if(program_->types.begin(), program_->types.end(),
                [&](const MirType &candidate) { return candidate.id == slot.type; });
            if (type != program_->types.end() && type->declaration_kind == TypeDecl::Kind::Enum) {
                cleanup.actions.push_back({ MirCleanupAction::Kind::DestroyOwnedFields,
                    slot_id, std::nullopt, slot.span });
            } else if (type != program_->types.end()
                && type->declaration_kind == TypeDecl::Kind::Struct) {
                for (auto field = type->fields.rbegin(); field != type->fields.rend(); ++field) {
                    std::unordered_set<TypeId> owned_visiting;
                    if (!is_heap_owned(*program_, field->type, owned_visiting, nullptr))
                        continue;
                    auto path = slot.projections;
                    path.push_back({ LocationProjection::Kind::Field, field->declaration });
                    if (const auto child = slot_for_path(function.slots[root_slot(slot).value_or(slot_id)], path)) {
                        self(*child, self);
                    }
                }
            } else {
                cleanup.actions.push_back({ MirCleanupAction::Kind::DestroyOwnedFields,
                    slot_id, std::nullopt, slot.span });
            }
            if (slot.storage == MirStorageKind::Heap) {
                cleanup.actions.push_back({ MirCleanupAction::Kind::ReleaseStorage,
                    slot_id, std::nullopt, slot.span });
            }
        };
        const auto heap_owned = [&](TypeId type_id) {
            std::unordered_set<TypeId> visiting;
            return is_heap_owned(*program_, type_id, visiting, nullptr);
        };
        for (const auto &slot : function.slots) {
            const bool forced = std::find(forced_slots.begin(), forced_slots.end(), slot.id)
                != forced_slots.end();
            if (!slot.projections.empty() || slot.id >= tracked.size()
                || !heap_owned(slot.type)
                || (!all_live && !forced && slot.scope_depth <= max_depth)
                || state[slot.id] != OwnerState::Live) {
                continue;
            }
            emit_destroy(slot.id, emit_destroy);
        }
        if (cleanup.actions.empty()) {
            return std::optional<std::uint32_t> { };
        }
        const auto id = cleanup.id;
        function.cleanup_blocks.push_back(std::move(cleanup));
        return std::optional<std::uint32_t> { id };
    };

    for (std::size_t index = 0; index < function.blocks.size(); ++index) {
        if (!function.blocks[index].terminator.has_value()) {
            continue;
        }
        const auto &block = function.blocks[index];
        auto &terminator = *function.blocks[index].terminator;
        const auto state_for = [&](const auto &facts) {
            OwnerStates state(function.slots.size(), OwnerState::Uninit);
            for (const auto &fact : facts) {
                if (fact.slot < state.size())
                    state[fact.slot] = fact.state;
            }
            return state;
        };
        const auto state = state_for(block.owner_exit_states);
        for (auto &edge : terminator.successors) {
            const auto *target = find_block(function, edge.target);
            if (target == nullptr)
                continue;
            const auto edge_state = state_for(edge.owner_states);
            std::vector<SlotId> forced_slots;
            for (const auto &fact : target->owner_states) {
                if (fact.slot < edge_state.size()
                    && fact.state == OwnerState::Moved
                    && edge_state[fact.slot] == OwnerState::Live) {
                    forced_slots.push_back(fact.slot);
                }
            }
            edge.cleanup_block = append_cleanup(edge.id, edge.kind, edge.target,
                target->scope_depth, false, edge_state, forced_slots);
        }
        if (terminator.kind == MirTerminatorKind::Return) {
            terminator.cleanup_block = append_cleanup(next_synthetic_edge++,
                MirEdgeKind::Return, std::nullopt, 0, true, state, { });
        }
    }
}

BorrowCheckResult BorrowChecker::check(MirProgram &program, bool check_unsafe)
{
    program_ = &program;
    check_unsafe_ = check_unsafe;
    diagnostics_.clear();
    dependency_summaries_.clear();
    final_pass_ = false;
    bool changed = true;
    std::size_t iteration = 0;
    while (changed && iteration++ <= program.functions.size() + 1) {
        changed = false;
        for (auto &function : program.functions)
            changed = check_function(function) || changed;
    }
    final_pass_ = true;
    for (auto &function : program.functions) {
        (void)check_function(function);
    }
    return { std::move(diagnostics_) };
}

BorrowCheckResult BorrowChecker::materialize_cleanup(MirProgram &program)
{
    program_ = &program;
    diagnostics_.clear();
    for (auto &function : program.functions)
        materialize_cleanup_for_function(function);
    return { std::move(diagnostics_) };
}

} // namespace ryo::compiler
