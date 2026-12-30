#include <ryo/compiler/control_flow.hpp>
#include <ryo/compiler/core.hpp>
#include <ryo/compiler/ir.hpp>
#include <ryo/compiler/primitives.hpp>
#include <ryo/compiler/storage_layout.hpp>

#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <format>
#include <limits>
#include <ranges>
#include <set>
#include <unordered_set>
#include <utility>

namespace ryo::compiler {

namespace {

struct SpanScope {
    SourceSpan &current;
    SourceSpan previous;
    ~SpanScope() { current = previous; }
};

bool is_unary_operator(ScalarOperator operation)
{
    return operation == ScalarOperator::Negate || operation == ScalarOperator::BitwiseNot
        || operation == ScalarOperator::LogicalNot;
}

bool is_binary_operator(ScalarOperator operation)
{
    return operation >= ScalarOperator::Add && operation <= ScalarOperator::LogicalOr;
}

bool is_mir_binary_operator(ScalarOperator operation)
{
    return is_binary_operator(operation) && operation != ScalarOperator::LogicalAnd
        && operation != ScalarOperator::LogicalOr;
}

class FunctionLowerer {
public:
    FunctionLowerer(const HIRProgram &program, const HIRFunction &function, MirProgram &output)
        : program_(program)
        , function_(function)
        , output_(output)
    {
        mir_.id = function_.id;
        mir_.declaration = function_.declaration;
        mir_.name = function_.name;
        mir_.role = function_.role;
        mir_.closure = function_.closure;
        mir_.test_origin = function_.test_origin;
        mir_.external_symbol = function_.external_symbol;
        mir_.export_symbol = function_.export_symbol;
        mir_.external_c_abi = function_.external_c_abi;
        mir_.c_variadic = function_.c_variadic;
        mir_.effect_bounds = function_.effect_bounds;
        mir_.file_index = function_.file_index;
        active_span_ = function_.span;
        mir_.blocks.push_back(
            MirBlock { .id = 0, .scope_depth = 0, .span = { }, .parameters = { } });
        mir_.blocks.front().span = function_.span;
        current_ = 0;
        enter_scope();
        if (function_.receiver.has_value()) {
            const auto &receiver = *function_.receiver;
            const auto slot
                = make_slot(LocationRootKind::Parameter, receiver.declaration, receiver.type);
            mir_.slots[slot].span = receiver.span;
            slots_by_declaration_.emplace(receiver.declaration, slot);
            scopes_.back().push_back(slot);
            mir_.parameter_slots.push_back(slot);
        }
        for (const auto &parameter : function_.parameters) {
            const auto slot
                = make_slot(LocationRootKind::Parameter, parameter.declaration, parameter.type);
            mir_.slots[slot].span = parameter.span;
            slots_by_declaration_.emplace(parameter.declaration, slot);
            scopes_.back().push_back(slot);
            mir_.parameter_slots.push_back(slot);
        }
        for (const auto &capture : function_.captures) {
            const auto slot
                = make_slot(LocationRootKind::Parameter, capture.declaration, capture.type);
            if (const auto *source = declaration(capture.declaration))
                mir_.slots[slot].read_only = source->read_only;
            slots_by_declaration_.emplace(capture.declaration, slot);
            mir_.captures.push_back(slot);
        }
        mir_.return_type = function_.return_type;
    }

    MirFunction lower()
    {
        if (function_.external_symbol.has_value())
            return std::move(mir_);
        lower_statements(function_.body, false);
        if (!mir_.blocks[current_].terminator.has_value()) {
            MirTerminator terminator;
            bool has_predecessor = current_ == 0;
            for (const auto &block : mir_.blocks) {
                if (!block.terminator.has_value())
                    continue;
                for (const auto &successor : block.terminator->successors) {
                    if (successor.target == current_)
                        has_predecessor = true;
                }
            }
            terminator.kind
                = has_predecessor ? MirTerminatorKind::Return : MirTerminatorKind::Unreachable;
            terminator.span = active_span_;
            cleanup_scopes(0);
            mir_.blocks[current_].terminator = std::move(terminator);
        }
        for (auto &block : mir_.blocks) {
            if (block.terminator.has_value())
                continue;
            MirTerminator terminator;
            terminator.kind = MirTerminatorKind::Unreachable;
            terminator.span = block.span;
            block.terminator = std::move(terminator);
        }
        build_cleanup_unwind();
        return std::move(mir_);
    }

private:
    friend struct ryo::compiler::MirCleanupLowering;

    struct Value {
        ValueId id = 0;
        TypeId type = 0;
        HIRValueCategory category = HIRValueCategory::Value;
        std::optional<SlotId> slot;
    };

    struct LoopTargets {
        BlockId condition = 0;
        BlockId exit = 0;
        std::size_t scope_depth = 0;
    };

    struct ActiveHandler {
        TypeId effect = 0;
        std::string operation;
        FunctionId function = 0;
    };

    const HIRProgram &program_;
    const HIRFunction &function_;
    MirProgram &output_;
    MirFunction mir_;
    BlockId current_ = 0;
    NodeId next_instruction_ = 0;
    ValueId next_value_ = 0;
    EdgeId next_edge_ = 0;
    DeclarationId next_temporary_ = std::numeric_limits<DeclarationId>::max();
    std::unordered_map<DeclarationId, SlotId> slots_by_declaration_;
    std::unordered_map<NodeId, SlotId> call_expansion_slots_;
    std::vector<std::vector<SlotId>> scopes_;
    std::vector<ScopeId> scope_ids_;
    std::unordered_map<ValueId, TypeId> value_types_;
    std::vector<NodeId> handler_ids_;

    TypeId builtin_type(std::string_view name)
    {
        for (const auto &type : output_.types.records)
            if (type.kind == HIRType::Kind::Named && type.name == name && type.layout)
                return type.id;
        std::abort();
    }

    void set_pending(SlotId slot, bool pending)
    {
        const auto value
            = emit(MirOpcode::Constant, builtin_type("bool"), pending ? "true" : "false");
        emit(MirOpcode::Initialize, builtin_type("bool"), { }, { value->id }, { }, slot, false);
    }

    MirBlock &cleanup_block() { return mir_.blocks[current_]; }

    ValueId cleanup_instruction(MirInstruction instruction, bool has_result)
    {
        const auto value = emit(instruction.opcode, instruction.type, std::move(instruction.text),
            std::move(instruction.operands), std::move(instruction.slots), instruction.destination,
            has_result);
        return value ? value->id : 0;
    }

    void invoke_cleanup(std::size_t index, bool unwinding)
    {
        const auto &cleanup = mir_.cleanups[index];
        MirCleanupLowering::emit(
            *this, cleanup, builtin_type("bool"), active_span_, unwinding,
            [&] {
                auto call = cleanup_prototypes_.at(index);
                call.id = next_instruction_++;
                call.scope = scope_ids_.back();
                call.operands.clear();
                for (const auto slot : cleanup.arguments)
                    call.operands.push_back(load_slot(slot, false)->id);
                call.result.reset();
                // Exit-time dispatch must respect the current dynamic masks.
                call.static_handler.reset();
                call.handler_scopes = cleanup.handler_scopes;
                if (!mir_.cleanups[index].action)
                    mir_.cleanups[index].action = call.id;
                mir_.blocks[current_].instructions.push_back(std::move(call));
            },
            [&] { terminate_panic(); });
    }

    void cleanup_scopes(std::size_t depth)
    {
        for (std::size_t i = mir_.cleanups.size(); i-- > 0;)
            if (std::find(scope_ids_.begin() + static_cast<std::ptrdiff_t>(depth), scope_ids_.end(),
                    mir_.cleanups[i].scope)
                != scope_ids_.end())
                invoke_cleanup(i, false);
    }

    void register_cleanup(NodeId expression)
    {
        const auto &source = program_.expressions[expression];
        MirCleanup cleanup;
        cleanup.panic = source.kind == HIRExpressionKind::Panic;
        cleanup.handler_scopes = handler_ids_;
        cleanup.scope = scope_ids_.back();
        if (!cleanup.panic) {
            const auto result = lower_expression(expression, false, true);
            if (!result)
                return;
            auto call = std::move(mir_.blocks[current_].instructions.back());
            mir_.blocks[current_].instructions.pop_back();
            if (call.opcode == MirOpcode::Print && !call.slots.empty()) {
                const auto value = load_slot(call.slots.front(), false);
                call.operands = { value->id };
                call.slots.clear();
            }
            for (const auto operand : call.operands) {
                const auto type = value_types_.at(operand);
                const auto slot = cleanup_slot(type);
                emit(MirOpcode::Initialize, type, { }, { operand }, { }, slot, false);
                cleanup.arguments.push_back(slot);
            }
            call.operands.clear();
            call.result.reset();
            call.slots.clear();
            cleanup_prototypes_.push_back(std::move(call));
        } else {
            cleanup_prototypes_.emplace_back();
        }
        const auto pending = cleanup_slot(builtin_type("bool"));
        cleanup.pending = pending;
        mir_.cleanups.push_back(std::move(cleanup));
        set_pending(pending, true);
    }

    void build_cleanup_unwind()
    {
        if (mir_.cleanups.empty())
            return;
        mir_.unwind_target = cleanup_slot(pointer_type(builtin_type("bool")));
        mir_.unwind_result = cleanup_slot(pointer_type(builtin_type("bool")));
        mir_.unwind_result_size = cleanup_slot(builtin_type("usize"));
        current_ = new_block();
        mir_.unwind_entry = current_;
        for (std::size_t i = mir_.cleanups.size(); i-- > 0;)
            invoke_cleanup(i, true);
        MirTerminator end;
        end.kind = MirTerminatorKind::Unwind;
        end.span = active_span_;
        mir_.blocks[current_].terminator = std::move(end);
        // Pending bits are shared by the original invocation and its callbacks.
        const auto entry = current_;
        current_ = new_block();
        for (const auto &cleanup : mir_.cleanups)
            set_pending(cleanup.pending, false);
        auto initializers = std::move(mir_.blocks[current_].instructions);
        mir_.blocks.pop_back();
        auto &instructions = mir_.blocks.front().instructions;
        instructions.insert(instructions.begin(), initializers.begin(), initializers.end());
        current_ = entry;
    }

    void enter_scope()
    {
        const auto id = static_cast<ScopeId>(mir_.scopes.size());
        mir_.scopes.push_back({ id,
            scope_ids_.empty() ? std::nullopt : std::optional<ScopeId> { scope_ids_.back() } });
        scope_ids_.push_back(id);
        scopes_.emplace_back();
    }

    void leave_scope()
    {
        cleanup_scopes(scope_ids_.size() - 1);
        scope_ids_.pop_back();
        scopes_.pop_back();
    }
    std::vector<LoopTargets> loops_;
    std::vector<TypeId> handle_result_types_;
    std::vector<std::vector<ActiveHandler>> active_handlers_;
    // Registration-time call recipes stay in the lowerer. MIR records only a
    // concrete action instruction and the slots containing its saved operands.
    std::vector<MirInstruction> cleanup_prototypes_;
    SourceSpan active_span_;

    [[nodiscard]] const HIRDeclaration *declaration(DeclarationId id) const
    {
        return id < program_.declarations.size() ? &program_.declarations[id] : nullptr;
    }

    SlotId make_slot(LocationRootKind root_kind, DeclarationId root, TypeId type,
        std::vector<LocationProjection> projections = { })
    {
        const auto id = static_cast<SlotId>(mir_.slots.size());
        mir_.slots.push_back({ .id = id,
            .root_kind = root_kind,
            .root_declaration = root,
            .type = type,
            .projections = std::move(projections),
            .scope_depth = static_cast<std::uint32_t>(scopes_.empty() ? 0 : scopes_.size() - 1),
            .scope = scope_ids_.back(),
            .lifetime = std::nullopt,
            .pointer_value = std::nullopt,
            .span = active_span_ });
        if (root_kind == LocationRootKind::Local || root_kind == LocationRootKind::Parameter
            || root_kind == LocationRootKind::Global) {
            if (const auto *source = declaration(root))
                mir_.slots.back().declared_alignment = source->declared_alignment;
            const auto lifetime = program_.lifetimes.declarations.find(root);
            if (lifetime != program_.lifetimes.declarations.end())
                mir_.slots.back().lifetime = lifetime->second;
        }
        return id;
    }

    TypeId pointer_type(TypeId element, bool read_only = false)
    {
        return output_.types.pointer_type(element, read_only);
    }

    SlotId indirect_slot(TypeId type, ValueId pointer)
    {
        const auto slot = make_slot(LocationRootKind::Indirect, next_temporary_--, type);
        mir_.slots[slot].pointer_value = pointer;
        mir_.slots[slot].read_only
            = output_.types.records[output_.types.resolve_alias(value_types_.at(pointer))]
                  .read_only;
        return slot;
    }

    SlotId temporary_slot(TypeId type)
    {
        const auto declaration = next_temporary_--;
        const auto slot = make_slot(LocationRootKind::Temporary, declaration, type);
        scopes_.back().push_back(slot);
        return slot;
    }

    SlotId cleanup_slot(TypeId type)
    {
        const auto declaration = next_temporary_--;
        const auto slot = make_slot(LocationRootKind::Temporary, declaration, type);
        mir_.slots[slot].scope = scope_ids_.front();
        mir_.slots[slot].scope_depth = 0;
        return slot;
    }

    SlotId project_slot(SlotId base, DeclarationId member, TypeId type,
        LocationProjection::Kind kind = LocationProjection::Kind::Field,
        std::optional<ValueId> pointer_value = std::nullopt)
    {
        const auto &base_slot = mir_.slots[base];
        auto projections = base_slot.projections;
        const auto base_pointer_value = base_slot.pointer_value;
        const auto scope = base_slot.scope;
        const auto lifetime = base_slot.lifetime;
        const auto &base_type = output_.types.records[output_.types.resolve_alias(base_slot.type)];
        const bool read_only
            = kind == LocationProjection::Kind::Index && base_type.kind == HIRType::Kind::Slice
            ? base_type.read_only
            : base_slot.read_only;
        const auto root_kind = base_slot.root_kind;
        const auto root_declaration = base_slot.root_declaration;
        projections.push_back({ kind, member, std::nullopt });
        const auto slot = make_slot(root_kind, root_declaration, type, std::move(projections));
        mir_.slots[slot].scope = scope;
        mir_.slots[slot].lifetime = lifetime;
        mir_.slots[slot].read_only = read_only;
        mir_.slots[slot].pointer_value
            = pointer_value.has_value() ? pointer_value : base_pointer_value;
        return slot;
    }

    std::optional<SlotId> lower_slot(NodeId expression_id)
    {
        if (expression_id >= program_.expressions.size()
            || mir_.blocks[current_].terminator.has_value()) {
            return std::nullopt;
        }
        const auto &expression = program_.expressions[expression_id];
        if (expression.kind == HIRExpressionKind::Index && expression.call_argument_expansion
            && expression.tuple_index && expression.operand) {
            if (const auto expanded = call_expansion_slots_.find(*expression.operand);
                expanded != call_expansion_slots_.end()) {
                const auto &tuple
                    = output_.types
                          .records[output_.types.resolve_alias(mir_.slots[expanded->second].type)];
                if (tuple.kind != HIRType::Kind::Tuple
                    || *expression.tuple_index >= tuple.arguments.size())
                    return std::nullopt;
                return project_slot(expanded->second,
                    static_cast<DeclarationId>(*expression.tuple_index), expression.type,
                    LocationProjection::Kind::TupleElement);
            }
        }
        if (expression.category == HIRValueCategory::Never) {
            lower_expression(expression_id, false);
            return std::nullopt;
        }
        if (expression.location.has_value()) {
            const auto &path = *expression.location;
            std::optional<SlotId> current;
            if (path.root.kind == HIRLocationRoot::Kind::Indirect
                && path.root.pointer_value.has_value()) {
                const auto pointer = lower_expression(*path.root.pointer_value, false);
                if (pointer.has_value()) {
                    current = indirect_slot(path.root_type, pointer->id);
                }
            } else if (path.root.kind == HIRLocationRoot::Kind::Global
                && path.root.declaration.has_value()) {
                const auto declaration = *path.root.declaration;
                const auto found = slots_by_declaration_.find(declaration);
                if (found != slots_by_declaration_.end())
                    current = found->second;
                else {
                    current = make_slot(LocationRootKind::Global, declaration, path.root_type);
                    mir_.slots[*current].scope = 0;
                    mir_.slots[*current].scope_depth = 0;
                    // A slice element can have different access from its global descriptor.
                    mir_.slots[*current].read_only = program_.declarations[declaration].read_only;
                    slots_by_declaration_.emplace(declaration, *current);
                }
            } else if (path.root.kind == HIRLocationRoot::Kind::Temporary
                && path.root.initializer.has_value()) {
                const auto initial = lower_expression(*path.root.initializer, true);
                if (!initial.has_value())
                    return std::nullopt;
                const auto global
                    = program_.lifetimes.global_temporaries.find(*path.root.initializer);
                current = global == program_.lifetimes.global_temporaries.end()
                    ? temporary_slot(path.root_type)
                    : make_slot(LocationRootKind::Global, global->second, path.root_type);
                const auto lifetime = program_.lifetimes.temporaries.find(*path.root.initializer);
                if (lifetime != program_.lifetimes.temporaries.end())
                    mir_.slots[*current].lifetime = lifetime->second;
                emit(MirOpcode::Initialize, path.root_type, { }, { initial->id }, { }, current,
                    false);
            } else {
                if (path.root.declaration.has_value()) {
                    const auto found = slots_by_declaration_.find(*path.root.declaration);
                    if (found != slots_by_declaration_.end())
                        current = found->second;
                }
            }
            if (current.has_value()) {
                for (const auto &projection : path.projections) {
                    if (projection.kind == HIRLocationProjection::Kind::Index
                        && projection.index.has_value()) {
                        const auto aggregate_type
                            = output_.types.resolve_alias(mir_.slots[*current].type);
                        const auto &aggregate = output_.types.records[aggregate_type];
                        if ((aggregate.kind != HIRType::Kind::Array
                                && aggregate.kind != HIRType::Kind::Slice)
                            || aggregate.arguments.size() != 1)
                            return std::nullopt;
                        auto base = *current;
                        if (aggregate.kind == HIRType::Kind::Slice) {
                            // Snapshot the descriptor before evaluating an index
                            // that may mutate the source slice.
                            const auto slice = load_slot(base, false);
                            if (!slice)
                                return std::nullopt;
                            base = temporary_slot(aggregate_type);
                            emit(MirOpcode::Initialize, aggregate_type, { }, { slice->id }, { },
                                base, false);
                        }
                        const auto index = lower_expression(*projection.index, false);
                        if (!index.has_value())
                            return std::nullopt;
                        const auto element = aggregate.arguments.front().type_id();
                        const auto slot
                            = project_slot(base, 0, element, LocationProjection::Kind::Index);
                        mir_.slots[slot].projections.back().index = index->id;
                        const auto address = emit(MirOpcode::AddressOf,
                            pointer_type(element, mir_.slots[slot].read_only), { }, { }, { slot });
                        current = indirect_slot(element, address->id);
                        continue;
                    }
                    if (projection.kind == HIRLocationProjection::Kind::TupleElement) {
                        const auto &tuple
                            = output_.types
                                  .records[output_.types.resolve_alias(mir_.slots[*current].type)];
                        current = project_slot(*current, projection.declaration,
                            tuple.arguments.at(projection.declaration).type_id(),
                            LocationProjection::Kind::TupleElement);
                        continue;
                    }
                    const auto *member = declaration(projection.declaration);
                    if (member == nullptr)
                        return std::nullopt;
                    auto projected_type = member->type;
                    const auto base_type = program_.types.resolve_alias(mir_.slots[*current].type);
                    if (projection.kind == HIRLocationProjection::Kind::Field
                        && base_type < program_.types.records.size()) {
                        const auto &fields = program_.types.records[base_type].fields;
                        const auto field = std::find_if(
                            fields.begin(), fields.end(), [&](const HIRField &candidate) {
                                return candidate.declaration == member->id;
                            });
                        if (field != fields.end())
                            projected_type = field->type;
                    }
                    current = project_slot(*current, member->id, projected_type,
                        projection.kind == HIRLocationProjection::Kind::EnumPayload
                            ? LocationProjection::Kind::EnumPayload
                            : LocationProjection::Kind::Field);
                }
                return current;
            }
        }
        return std::nullopt;
    }

    std::optional<Value> emit(MirOpcode opcode, TypeId type, std::string text = { },
        std::vector<ValueId> operands = { }, std::vector<SlotId> slots = { },
        std::optional<SlotId> destination = std::nullopt, bool has_result = true)
    {
        MirInstruction instruction;
        instruction.id = next_instruction_++;
        instruction.scope = scope_ids_.back();
        instruction.opcode = opcode;
        instruction.type = type;
        instruction.text = std::move(text);
        instruction.operands = std::move(operands);
        instruction.slots = std::move(slots);
        instruction.destination = destination;
        instruction.span = active_span_;
        instruction.handler_scopes = handler_ids_;
        if (!has_result) {
            mir_.blocks[current_].instructions.push_back(std::move(instruction));
            return std::nullopt;
        }
        instruction.result = next_value_++;
        value_types_.emplace(*instruction.result, type);
        const Value result { *instruction.result, type,
            type < program_.types.records.size() ? category_for_type(type)
                                                 : HIRValueCategory::Value,
            destination };
        mir_.blocks[current_].instructions.push_back(std::move(instruction));
        return result;
    }

    [[nodiscard]] HIRValueCategory category_for_type(TypeId type) const
    {
        if (type >= program_.types.records.size()) {
            return HIRValueCategory::Value;
        }
        const auto kind = program_.types.records[type].kind;
        if (kind == HIRType::Kind::Never)
            return HIRValueCategory::Never;
        return HIRValueCategory::Value;
    }

    std::optional<Value> load_slot(SlotId slot, bool consume)
    {
        static_cast<void>(consume);
        const auto slot_type = mir_.slots[slot].type;
        auto value = emit(MirOpcode::Read, slot_type, { }, { }, { slot });
        if (value.has_value())
            value->slot = slot;
        return value;
    }

    std::optional<Value> lower_body(const std::vector<NodeId> &body, TypeId result_type)
    {
        enter_scope();
        std::optional<Value> result;
        for (std::size_t index = 0; index < body.size(); ++index) {
            if (mir_.blocks[current_].terminator)
                break;
            const auto &statement = program_.statements[body[index]];
            if (index + 1 == body.size() && statement.kind == HIRStatementKind::Expression
                && statement.expression)
                result = lower_expression(*statement.expression, true);
            else
                lower_statement(statement);
        }
        leave_scope();
        if (!mir_.blocks[current_].terminator
            && output_.types.records[output_.types.resolve_alias(result_type)].kind
                == HIRType::Kind::Never) {
            mir_.blocks[current_].terminator = MirTerminator { MirTerminatorKind::Unreachable };
            return std::nullopt;
        }
        if (!result && !mir_.blocks[current_].terminator)
            result = emit(MirOpcode::Constant, result_type, "unit");
        return result;
    }

    std::optional<Value> lower_expression(NodeId expression_id, bool consume, bool deferred = false)
    {
        if (expression_id >= program_.expressions.size()
            || mir_.blocks[current_].terminator.has_value()) {
            return std::nullopt;
        }
        const auto &expression = program_.expressions[expression_id];
        SpanScope span_scope { active_span_, active_span_ };
        active_span_ = expression.span;
        if (expression.kind == HIRExpressionKind::Index && expression.call_argument_expansion
            && expression.tuple_index && expression.operand
            && !call_expansion_slots_.contains(*expression.operand)) {
            const auto tuple = lower_expression(*expression.operand, true);
            if (!tuple.has_value())
                return std::nullopt;
            const auto slot = temporary_slot(tuple->type);
            emit(MirOpcode::Initialize, tuple->type, { }, { tuple->id }, { }, slot, false);
            call_expansion_slots_.emplace(*expression.operand, slot);
        }
        if (expression.kind == HIRExpressionKind::Panic) {
            terminate_panic();
            return std::nullopt;
        }
        if (expression.kind == HIRExpressionKind::Block)
            return lower_body(expression.body, expression.type);
        if (expression.kind == HIRExpressionKind::Catch) {
            const auto installation = current_;
            const auto join = new_block();
            const auto result = temporary_slot(expression.type);
            emit(MirOpcode::Catch, expression.type, { }, { }, { }, std::nullopt, false);
            const auto marker = mir_.blocks[current_].instructions.size() - 1;
            mir_.blocks[current_].instructions[marker].handler_scope = expression.id;
            for (const auto &clause : expression.catch_clauses) {
                const auto target = new_block();
                mir_.blocks[installation].instructions[marker].catch_clauses.push_back(
                    { clause.pattern, target });
            }
            for (std::size_t index = 0; index < expression.catch_clauses.size(); ++index) {
                const auto &clause = expression.catch_clauses[index];
                current_
                    = mir_.blocks[installation].instructions[marker].catch_clauses[index].target;
                enter_scope();
                for (const auto &parameter : clause.parameters) {
                    const auto slot
                        = make_slot(LocationRootKind::Local, parameter.declaration, parameter.type);
                    slots_by_declaration_.emplace(parameter.declaration, slot);
                    scopes_.back().push_back(slot);
                    const auto value = next_value_++;
                    value_types_.emplace(value, parameter.type);
                    mir_.blocks[current_].parameters.push_back({ value, parameter.type });
                    emit(MirOpcode::Initialize, parameter.type, { }, { value }, { }, slot, false);
                }
                const auto value = lower_expression(clause.body, true);
                if (value)
                    emit(MirOpcode::Initialize, expression.type, { }, { value->id }, { }, result,
                        false);
                leave_scope();
                branch_to(join);
            }
            current_ = installation;
            handler_ids_.push_back(expression.id);
            const auto value = lower_expression(*expression.operand, true);
            handler_ids_.pop_back();
            if (value)
                emit(
                    MirOpcode::Initialize, expression.type, { }, { value->id }, { }, result, false);
            branch_to(join);
            current_ = join;
            if (output_.types.records[output_.types.resolve_alias(expression.type)].kind
                == HIRType::Kind::Never) {
                mir_.blocks[current_].terminator = MirTerminator { MirTerminatorKind::Unreachable };
                return std::nullopt;
            }
            return load_slot(result, consume);
        }
        if (expression.kind == HIRExpressionKind::Handle) {
            std::vector<ValueId> entries;
            auto bindings = expression.handler_bindings;
            if (!expression.handler_entry)
                return std::nullopt;
            const auto entry_id = *expression.handler_entry;
            const auto entry = lower_expression(entry_id, true);
            if (!entry.has_value())
                return std::nullopt;
            const auto captured = entries.size();
            entries.push_back(entry->id);
            std::optional<std::size_t> snapshot;
            for (auto &binding : bindings) {
                for (auto &operation : binding.operations) {
                    operation.entry = captured;
                    if (!operation.dereference_receiver) {
                        if (!output_.types.equivalent(entry->type, operation.receiver_type)) {
                            operation.entry = entries.size();
                            entries.push_back(emit(
                                MirOpcode::Convert, operation.receiver_type, { }, { entry->id })
                                    ->id);
                        }
                        continue;
                    }
                    if (!snapshot) {
                        const auto type
                            = program_.types.records[program_.expressions[entry_id].type]
                                  .arguments.front()
                                  .type_id();
                        snapshot = entries.size();
                        entries.push_back(load_slot(indirect_slot(type, entry->id), true)->id);
                    }
                    operation.entry = *snapshot;
                    operation.dereference_receiver = false;
                }
            }
            std::vector<ActiveHandler> handlers;
            for (const auto &binding : bindings)
                for (const auto &operation : binding.operations)
                    handlers.push_back({ binding.effect_type, operation.name, operation.function });
            emit(MirOpcode::HandleBegin, expression.type, { }, std::move(entries), { },
                std::nullopt, false);
            mir_.blocks[current_].instructions.back().handler_scope = expression.id;
            mir_.blocks[current_].instructions.back().handler_bindings = std::move(bindings);
            active_handlers_.push_back(std::move(handlers));
            handler_ids_.push_back(expression.id);
            const auto body_block = new_block();
            branch_to(body_block);
            current_ = body_block;

            std::optional<Value> body;
            handle_result_types_.push_back(expression.type);
            if (expression.operand.has_value()) {
                body = lower_expression(*expression.operand, true);
            } else {
                body = lower_body(expression.body, expression.type);
            }
            active_handlers_.pop_back();
            handler_ids_.pop_back();
            handle_result_types_.pop_back();
            if (!body.has_value()) {
                const auto boundary = new_block();
                current_ = boundary;
                mir_.blocks[current_].effect_completion_entry = true;
                auto result = emit(MirOpcode::HandleEnd, expression.type);
                mir_.blocks[current_].instructions.back().handler_scope = expression.id;
                const auto continuation = new_block();
                branch_to(continuation);
                current_ = continuation;
                return result;
            }
            const auto boundary = new_block();
            branch_to(boundary);
            current_ = boundary;
            auto result = emit(MirOpcode::HandleEnd, expression.type, { }, { body->id });
            mir_.blocks[current_].instructions.back().handler_scope = expression.id;
            return result;
        }
        if (expression.kind == HIRExpressionKind::Resume) {
            std::vector<ValueId> operands;
            if (expression.operand.has_value()) {
                const auto value = lower_expression(*expression.operand, true);
                if (!value.has_value())
                    return std::nullopt;
                operands.push_back(value->id);
            }
            return emit(MirOpcode::Resume, expression.type, { }, std::move(operands));
        }
        if (expression.kind == HIRExpressionKind::PropertyProjection) {
            if (!expression.property_projection || !expression.operand)
                return std::nullopt;
            const auto &base = program_.expressions[*expression.operand];
            std::optional<Value> projected;
            if (*expression.property_projection == HIRPropertyProjection::ArrayLength
                && base.category == HIRValueCategory::Location) {
                if (!lower_slot(*expression.operand))
                    return std::nullopt;
            } else {
                projected = lower_expression(*expression.operand, false);
                if (!projected.has_value())
                    return std::nullopt;
            }
            if (*expression.property_projection == HIRPropertyProjection::ArrayLength) {
                auto result = emit(MirOpcode::Constant, expression.type);
                if (!result.has_value())
                    return std::nullopt;
                auto &instruction = mir_.blocks[current_].instructions.back();
                if (expression.constant)
                    instruction.constant = MirConstant { *expression.constant };
                if (expression.constant)
                    if (const auto evaluated = evaluate(*expression.constant))
                        if (const auto *integer = std::get_if<BigInt>(&*evaluated)) {
                            instruction.integer_value = *integer;
                            instruction.constant.reset();
                        }
                return result;
            }
            auto result
                = emit(MirOpcode::PropertyProjection, expression.type, { }, { projected->id });
            if (result.has_value())
                mir_.blocks[current_].instructions.back().property_projection
                    = expression.property_projection;
            return result;
        }
        if ((expression.kind == HIRExpressionKind::Read
                || expression.kind == HIRExpressionKind::Dereference
                || expression.kind == HIRExpressionKind::Index
                || expression.kind == HIRExpressionKind::SliceRange)
            && expression.category == HIRValueCategory::Never) {
            // Evaluate the projection's base location before its index. A divergent
            // operand prevents the projection itself from producing a location.
            if (expression.operand) {
                const auto &base = program_.expressions[*expression.operand];
                if (base.category == HIRValueCategory::Location) {
                    if (!lower_slot(*expression.operand))
                        return std::nullopt;
                } else if (!lower_expression(*expression.operand, false)) {
                    return std::nullopt;
                }
            }
            for (const auto bound : { expression.index, expression.left, expression.right })
                if (bound && !lower_expression(*bound, false))
                    return std::nullopt;
            MirTerminator terminator;
            terminator.kind = MirTerminatorKind::Unreachable;
            terminator.span = active_span_;
            mir_.blocks[current_].terminator = std::move(terminator);
            return std::nullopt;
        }
        if ((expression.kind == HIRExpressionKind::Read
                || expression.kind == HIRExpressionKind::Dereference
                || expression.kind == HIRExpressionKind::Index)
            && expression.location.has_value()) {
            const auto slot = lower_slot(expression_id);
            return slot.has_value() ? load_slot(*slot, consume) : std::nullopt;
        }
        if (expression.kind == HIRExpressionKind::Print && expression.operand.has_value()) {
            const auto &source = program_.expressions[*expression.operand];
            std::vector<ValueId> operands;
            std::vector<SlotId> slots;
            if (source.category == HIRValueCategory::Location) {
                const auto slot = lower_slot(*expression.operand);
                if (!slot.has_value())
                    return std::nullopt;
                slots.push_back(*slot);
            } else {
                const auto value = lower_expression(*expression.operand, false);
                if (!value.has_value())
                    return std::nullopt;
                operands.push_back(value->id);
            }
            auto result = emit(
                MirOpcode::Print, expression.type, { }, std::move(operands), std::move(slots));
            mir_.blocks[current_].instructions.back().print_type = source.type;
            return result;
        }
        if (expression.kind == HIRExpressionKind::AddressOf && expression.operand.has_value()) {
            const auto slot = lower_slot(*expression.operand);
            if (!slot.has_value())
                return std::nullopt;
            return emit(MirOpcode::AddressOf, expression.type, { }, { }, { *slot });
        }
        if (expression.kind == HIRExpressionKind::Binary && expression.left.has_value()
            && expression.right.has_value()
            && (expression.scalar_operator == ScalarOperator::LogicalAnd
                || expression.scalar_operator == ScalarOperator::LogicalOr)) {
            const auto left = lower_expression(*expression.left, false);
            if (!left.has_value())
                return std::nullopt;
            const auto right_block = new_block();
            const auto short_block = new_block();
            const auto merge_block = new_block();
            const auto merged_slot = temporary_slot(expression.type);
            MirTerminator branch;
            branch.kind = MirTerminatorKind::ConditionalBranch;
            branch.span = active_span_;
            const bool conjunction = expression.scalar_operator == ScalarOperator::LogicalAnd;
            branch.operands.push_back(left->id);
            branch.successors = { edge(conjunction ? right_block : short_block, MirEdgeKind::True),
                edge(conjunction ? short_block : right_block, MirEdgeKind::False) };
            mir_.blocks[current_].terminator = std::move(branch);
            current_ = right_block;
            const auto right = lower_expression(*expression.right, false);
            if (right.has_value()) {
                emit(MirOpcode::Initialize, expression.type, { }, { right->id }, { }, merged_slot,
                    false);
                branch_to(merge_block);
            }
            current_ = short_block;
            const auto short_value
                = emit(MirOpcode::Constant, expression.type, conjunction ? "false" : "true");
            if (short_value.has_value()) {
                emit(MirOpcode::Initialize, expression.type, { }, { short_value->id }, { },
                    merged_slot, false);
                branch_to(merge_block);
            }
            current_ = merge_block;
            return load_slot(merged_slot, false);
        }
        if ((expression.kind == HIRExpressionKind::Constant
                || expression.kind == HIRExpressionKind::Integer
                || expression.kind == HIRExpressionKind::Boolean)
            && expression.operand) {
            const auto &base = program_.expressions[*expression.operand];
            if (base.category == HIRValueCategory::Location) {
                if (!lower_slot(*expression.operand))
                    return std::nullopt;
            } else if (!lower_expression(*expression.operand, false)) {
                return std::nullopt;
            }
        }
        std::vector<ValueId> operands;
        std::vector<DeclarationId> members;
        if (expression.kind == HIRExpressionKind::Call && expression.receiver.has_value()
            && expression.resolved_call.has_value()) {
            if (expression.resolved_call.has_value()) {
                const auto function = std::find_if(program_.functions.begin(),
                    program_.functions.end(), [&](const HIRFunction &item) {
                        return item.id == expression.resolved_call->function;
                    });
                if (function == program_.functions.end() || !function->receiver.has_value())
                    return std::nullopt;
            }
            std::optional<Value> receiver = lower_expression(*expression.receiver, true);
            if (!receiver.has_value())
                return std::nullopt;
            operands.push_back(receiver->id);
        }
        if (expression.kind == HIRExpressionKind::IndirectCall) {
            const auto pointer = lower_expression(*expression.operand, false);
            if (!pointer)
                return std::nullopt;
            operands.push_back(pointer->id);
        }
        for (const auto &argument_info : expression.arguments) {
            std::optional<Value> argument;
            argument = lower_expression(argument_info.value, true);
            if (!argument.has_value())
                return std::nullopt;
            operands.push_back(argument->id);
        }
        if (expression.kind == HIRExpressionKind::ConstructStruct) {
            for (const auto &[field, value_id] : expression.field_values) {
                static_cast<void>(field);
                const auto value = lower_expression(value_id, true);
                if (!value.has_value())
                    return std::nullopt;
                operands.push_back(value->id);
            }
        } else if (expression.kind == HIRExpressionKind::ConstructEnum
            && expression.operand.has_value()) {
            const auto value = lower_expression(*expression.operand, true);
            if (!value.has_value())
                return std::nullopt;
            operands.push_back(value->id);
        } else if ((expression.kind == HIRExpressionKind::Convert
                       || expression.kind == HIRExpressionKind::AlignCast
                       || expression.kind == HIRExpressionKind::ArrayToSlice
                       || expression.kind == HIRExpressionKind::SliceConstruct
                       || expression.kind == HIRExpressionKind::Unary)
            && expression.operand.has_value()) {
            const auto value = lower_expression(*expression.operand, true);
            if (!value.has_value())
                return std::nullopt;
            operands.push_back(value->id);
        } else if (expression.kind == HIRExpressionKind::SliceRange) {
            for (const auto child : { expression.operand, expression.left, expression.right }) {
                if (!child)
                    continue;
                const auto value = lower_expression(*child, false);
                if (!value)
                    return std::nullopt;
                operands.push_back(value->id);
            }
        } else if (expression.kind == HIRExpressionKind::SliceConstruct
            && expression.left.has_value() && expression.right.has_value()) {
            const auto pointer = lower_expression(*expression.left, true);
            if (!pointer.has_value())
                return std::nullopt;
            const auto length = lower_expression(*expression.right, true);
            if (!length.has_value())
                return std::nullopt;
            operands.push_back(pointer->id);
            operands.push_back(length->id);
        } else if (expression.kind == HIRExpressionKind::Binary && expression.left.has_value()
            && expression.right.has_value()) {
            const auto left = lower_expression(*expression.left, false);
            if (!left.has_value())
                return std::nullopt;
            const auto right = lower_expression(*expression.right, false);
            if (!right.has_value())
                return std::nullopt;
            operands.push_back(left->id);
            operands.push_back(right->id);
        }

        MirOpcode opcode = MirOpcode::Read;
        std::string text = expression.kind == HIRExpressionKind::Integer ? std::string { }
                                                                         : expression.operation;
        switch (expression.kind) {
        case HIRExpressionKind::Constant:
        case HIRExpressionKind::Integer:
        case HIRExpressionKind::Bytes:
        case HIRExpressionKind::Boolean:
            opcode = MirOpcode::Constant;
            break;
        case HIRExpressionKind::Null:
            opcode = MirOpcode::Null;
            break;
        case HIRExpressionKind::ConstructStruct:
            opcode = MirOpcode::ConstructStruct;
            for (const auto &field : expression.field_values)
                members.push_back(field.first);
            break;
        case HIRExpressionKind::ConstructTuple:
            opcode = MirOpcode::ConstructTuple;
            break;
        case HIRExpressionKind::ConstructArray:
            opcode = MirOpcode::ConstructArray;
            break;
        case HIRExpressionKind::ConstructEnum:
            opcode = MirOpcode::ConstructEnum;
            break;
        case HIRExpressionKind::Convert:
            opcode = MirOpcode::Convert;
            break;
        case HIRExpressionKind::AlignCast:
            opcode = MirOpcode::AlignCast;
            break;
        case HIRExpressionKind::ArrayToSlice:
            opcode = MirOpcode::ArrayToSlice;
            break;
        case HIRExpressionKind::SliceRange:
            opcode = MirOpcode::SliceRange;
            break;
        case HIRExpressionKind::SliceConstruct:
            opcode = MirOpcode::SliceConstruct;
            break;
        case HIRExpressionKind::TypeSize:
            opcode = MirOpcode::TypeSize;
            break;
        case HIRExpressionKind::TypeAlignment:
            opcode = MirOpcode::TypeAlignment;
            break;
        case HIRExpressionKind::PropertyProjection:
            return std::nullopt;
        case HIRExpressionKind::FunctionAddress:
            opcode = MirOpcode::FunctionAddress;
            break;
        case HIRExpressionKind::IndirectCall:
            opcode = MirOpcode::IndirectCall;
            break;
        case HIRExpressionKind::Call:
            opcode = MirOpcode::Call;
            break;
        case HIRExpressionKind::Perform:
            opcode = MirOpcode::Perform;
            break;
        case HIRExpressionKind::Dereference:
            opcode = MirOpcode::Read;
            break;
        case HIRExpressionKind::Unary:
            opcode = MirOpcode::Unary;
            break;
        case HIRExpressionKind::Binary:
            opcode = MirOpcode::Binary;
            break;
        case HIRExpressionKind::Read:
        case HIRExpressionKind::Index:
            opcode = MirOpcode::Read;
            break;
        case HIRExpressionKind::AddressOf:
        case HIRExpressionKind::Panic:
        case HIRExpressionKind::Print:
        case HIRExpressionKind::Handle:
        case HIRExpressionKind::Catch:
        case HIRExpressionKind::Block:
        case HIRExpressionKind::Resume:
            return std::nullopt;
        }
        auto result = emit(opcode, expression.type, std::move(text), std::move(operands));
        if (result.has_value()) {
            mir_.blocks[current_].instructions.back().span = expression.span;
            mir_.blocks[current_].instructions.back().scalar_operator = expression.scalar_operator;
            mir_.blocks[current_].instructions.back().integer_value = expression.integer_value;
            mir_.blocks[current_].instructions.back().floating_value = expression.floating_value;
            auto &instruction = mir_.blocks[current_].instructions.back();
            if (expression.constant
                && expression.constant->kind == ConstantExpression::Kind::Invalid)
                instruction.constant = MirUninitializedConstant { };
            else if (expression.constant)
                instruction.constant = MirConstant { *expression.constant };
            for (auto declaration : expression.captures)
                mir_.blocks[current_].instructions.back().slots.push_back(
                    slots_by_declaration_.at(declaration));
            if (expression.resolved_call.has_value()) {
                if (expression.resolved_call->interface_call)
                    mir_.blocks[current_].instructions.back().interface_call
                        = expression.resolved_call->interface_call;
                else
                    mir_.blocks[current_].instructions.back().callee
                        = expression.resolved_call->function;
                mir_.blocks[current_].instructions.back().generic_arguments
                    = expression.resolved_call->arguments;
            }
            if (expression.kind == HIRExpressionKind::Perform)
                mir_.blocks[current_].instructions.back().generic_arguments
                    = expression.effect_operation_arguments;
            mir_.blocks[current_].instructions.back().effect_operation
                = expression.effect_operation;
            mir_.blocks[current_].instructions.back().effect_type = expression.effect_type;
            if (expression.kind == HIRExpressionKind::Perform && expression.effect_type.has_value()
                && expression.effect_operation.has_value()) {
                for (auto &active_handler : std::views::reverse(active_handlers_)) {
                    // static handler resolution is lexical and only applies to the active handle
                    const auto found = std::find_if(active_handler.rbegin(), active_handler.rend(),
                        [&](const ActiveHandler &handler) {
                            return handler.effect == *expression.effect_type
                                && handler.operation == *expression.effect_operation;
                        });
                    if (found == active_handler.rend())
                        continue;
                    auto &instruction = mir_.blocks[current_].instructions.back();
                    instruction.static_handler = found->function;
                    break;
                }
            }
            if ((expression.kind == HIRExpressionKind::TypeSize
                    || expression.kind == HIRExpressionKind::TypeAlignment)
                && expression.layout_type.has_value()) {
                mir_.blocks[current_].instructions.back().type_operands
                    = { *expression.layout_type };
            }
            if (expression.kind == HIRExpressionKind::Perform && !handle_result_types_.empty())
                mir_.blocks[current_].instructions.back().continuation_result_type
                    = handle_result_types_.back();
            mir_.blocks[current_].instructions.back().variant = expression.variant;
            mir_.blocks[current_].instructions.back().members = std::move(members);
        }
        (void)consume;
        if (result.has_value() && result->category == HIRValueCategory::Never && !deferred) {
            MirTerminator terminator;
            terminator.kind = MirTerminatorKind::Unreachable;
            terminator.span = active_span_;
            mir_.blocks[current_].terminator = std::move(terminator);
            return std::nullopt;
        }
        return result;
    }

    std::vector<NodeId> lower_statements(const std::vector<NodeId> &statements, bool scope)
    {
        if (scope) {
            enter_scope();
            mir_.blocks[current_].scope_depth = static_cast<std::uint32_t>(scopes_.size() - 1);
        }
        for (const auto statement_id : statements) {
            if (mir_.blocks[current_].terminator.has_value())
                break;
            lower_statement(program_.statements[statement_id]);
        }
        std::vector<NodeId> result;
        if (scope) {
            leave_scope();
        }
        return result;
    }

    void lower_statement(const HIRStatement &statement)
    {
        SpanScope span_scope { active_span_, active_span_ };
        active_span_ = statement.span;
        if (statement.kind == HIRStatementKind::Block) {
            lower_statements(statement.body, true);
            return;
        }
        if (statement.kind == HIRStatementKind::Defer && statement.expression) {
            register_cleanup(*statement.expression);
            return;
        }
        if (statement.kind == HIRStatementKind::Local && statement.binding.has_value()) {
            const auto &binding = *statement.binding;
            const auto slot = make_slot(LocationRootKind::Local, binding.declaration, binding.type);
            if (const auto *source = declaration(binding.declaration))
                mir_.slots[slot].read_only = source->read_only;
            slots_by_declaration_.emplace(binding.declaration, slot);
            scopes_.back().push_back(slot);
            const auto initial = statement.expression.has_value()
                ? lower_expression(*statement.expression, true)
                : std::nullopt;
            if (initial.has_value())
                emit(MirOpcode::Initialize, binding.type, { }, { initial->id }, { }, slot, false);
            return;
        }
        if (statement.kind == HIRStatementKind::Return
            || statement.kind == HIRStatementKind::Complete) {
            MirTerminator terminator;
            terminator.kind = MirTerminatorKind::Return;
            terminator.span = active_span_;
            if (statement.expression.has_value()) {
                const auto value = lower_expression(*statement.expression, true);
                if (!value.has_value())
                    return;
                terminator.operands.push_back(value->id);
            }
            cleanup_scopes(0);
            mir_.blocks[current_].terminator = std::move(terminator);
            return;
        }
        if (statement.kind == HIRStatementKind::Assignment) {
            const auto destination = statement.expression.has_value()
                ? lower_slot(*statement.expression)
                : std::nullopt;
            if (!destination.has_value() || !statement.second_expression.has_value())
                return;
            const auto previous = statement.assignment_operator != ScalarOperator::None
                ? load_slot(*destination, false)
                : std::nullopt;
            auto value = lower_expression(*statement.second_expression, true);
            if (!value.has_value())
                return;
            if (previous) {
                value = emit(MirOpcode::Binary, mir_.slots[*destination].type, { },
                    { previous->id, value->id });
                mir_.blocks[current_].instructions.back().scalar_operator
                    = statement.assignment_operator;
            }
            emit(statement.is_initialization ? MirOpcode::Initialize : MirOpcode::Assign,
                mir_.slots[*destination].type, { }, { value->id }, { }, *destination, false);
            return;
        }
        if (statement.kind == HIRStatementKind::Expression && statement.expression.has_value()) {
            lower_expression(*statement.expression, false);
            return;
        }
        if (statement.kind == HIRStatementKind::If) {
            if (!statement.expression.has_value())
                return;
            const auto condition = lower_expression(*statement.expression, false);
            if (!condition.has_value())
                return;
            const auto then_block = new_block();
            const auto else_block = new_block();
            const auto merge_block = new_block();
            MirTerminator branch;
            branch.kind = MirTerminatorKind::ConditionalBranch;
            branch.span = active_span_;
            branch.operands.push_back(condition->id);
            branch.successors
                = { edge(then_block, MirEdgeKind::True), edge(else_block, MirEdgeKind::False) };
            mir_.blocks[current_].terminator = std::move(branch);
            current_ = then_block;
            lower_statements(statement.body, true);
            branch_to(merge_block);
            current_ = else_block;
            lower_statements(statement.else_body, true);
            branch_to(merge_block);
            current_ = merge_block;
            return;
        }
        if (statement.kind == HIRStatementKind::While) {
            const auto header = new_block();
            branch_to(header);
            current_ = header;
            const auto body = new_block();
            const auto exit = new_block();
            if (statement.expression) {
                const auto condition = lower_expression(*statement.expression, false);
                if (!condition)
                    return;
                MirTerminator branch;
                branch.kind = MirTerminatorKind::ConditionalBranch;
                branch.operands.push_back(condition->id);
                branch.successors
                    = { edge(body, MirEdgeKind::True), edge(exit, MirEdgeKind::False) };
                mir_.blocks[current_].terminator = std::move(branch);
            } else
                branch_to(body);
            loops_.push_back({ header, exit, scope_ids_.size() });
            current_ = body;
            lower_statements(statement.body, true);
            branch_to(header, MirEdgeKind::LoopBack);
            loops_.pop_back();
            current_ = exit;
            return;
        }
        if (statement.kind == HIRStatementKind::CompileTimeExpansion) {
            enter_scope();
            if (statement.expansion_input) {
                assert(statement.expression);
                const auto iterable = lower_expression(*statement.expression, true);
                if (!iterable)
                    return;
                const auto input = *statement.expansion_input;
                const auto input_slot
                    = make_slot(LocationRootKind::Local, input.declaration, input.type);
                slots_by_declaration_.emplace(input.declaration, input_slot);
                scopes_.back().push_back(input_slot);
                emit(MirOpcode::Initialize, input.type, { }, { iterable->id }, { }, input_slot,
                    false);
            }

            const auto exit = new_block();
            if (statement.expansion.empty())
                branch_to(exit);
            for (std::size_t index = 0; index < statement.expansion.size(); ++index) {
                const auto next = index + 1 == statement.expansion.size() ? exit : new_block();
                const auto loop_scope_depth = scope_ids_.size();
                enter_scope();
                const auto &iteration = statement.expansion[index];
                if (iteration.item && iteration.item_value) {
                    const auto &binding = *iteration.item;
                    const auto slot
                        = make_slot(LocationRootKind::Local, binding.declaration, binding.type);
                    if (const auto *source = declaration(binding.declaration))
                        mir_.slots[slot].read_only = source->read_only;
                    slots_by_declaration_.emplace(binding.declaration, slot);
                    scopes_.back().push_back(slot);
                    const auto initial = lower_expression(*iteration.item_value, true);
                    if (!initial) {
                        leave_scope();
                        current_ = next;
                        continue;
                    }
                    emit(MirOpcode::Initialize, binding.type, { }, { initial->id }, { }, slot,
                        false);
                }
                if (iteration.item.has_value() != iteration.item_value.has_value()) {
                    leave_scope();
                    current_ = next;
                    continue;
                }
                loops_.push_back({ next, exit, loop_scope_depth });
                lower_statements(iteration.body, true);
                loops_.pop_back();
                leave_scope();
                branch_to(next);
                current_ = next;
            }
            current_ = exit;
            leave_scope();
            return;
        }
        if (statement.kind == HIRStatementKind::Switch) {
            if (!statement.expression.has_value())
                return;
            const auto value = lower_expression(*statement.expression, false);
            if (!value.has_value())
                return;
            const bool value_switch = std::ranges::all_of(statement.cases,
                [](const auto &clause) { return clause.value.has_value() || clause.is_default; });
            if (value_switch) {
                const auto merge = new_block();
                auto check_block = current_;
                const HIRSwitchCase *default_case = nullptr;
                for (const auto &clause : statement.cases) {
                    current_ = check_block;
                    if (clause.is_default) {
                        default_case = &clause;
                        continue;
                    }
                    const auto case_value = lower_expression(*clause.value, false);
                    if (!case_value)
                        return;
                    const auto body_block = new_block();
                    const auto next_check = new_block();
                    const auto matched = emit(MirOpcode::Binary, builtin_type("bool"), { },
                        { value->id, case_value->id });
                    if (!matched)
                        return;
                    mir_.blocks[current_].instructions.back().scalar_operator
                        = ScalarOperator::Equal;
                    MirTerminator branch;
                    branch.kind = MirTerminatorKind::ConditionalBranch;
                    branch.span = active_span_;
                    branch.operands.push_back(matched->id);
                    branch.successors = { edge(body_block, MirEdgeKind::True),
                        edge(next_check, MirEdgeKind::False) };
                    mir_.blocks[current_].terminator = std::move(branch);
                    current_ = body_block;
                    lower_statements(clause.body, true);
                    branch_to(merge);
                    check_block = next_check;
                }
                if (default_case) {
                    current_ = check_block;
                    const auto body_block = new_block();
                    branch_to(body_block);
                    current_ = body_block;
                    lower_statements(default_case->body, true);
                    branch_to(merge);
                } else {
                    current_ = check_block;
                    branch_to(merge);
                }
                current_ = merge;
                return;
            }
            const auto source_slot = temporary_slot(value->type);
            emit(MirOpcode::Initialize, value->type, { }, { value->id }, { }, source_slot, false);
            const auto merge = new_block();
            std::vector<BlockId> targets;
            targets.reserve(statement.cases.size());
            for (std::size_t i = 0; i < statement.cases.size(); ++i)
                targets.push_back(new_block());
            MirTerminator terminator;
            terminator.kind = MirTerminatorKind::Switch;
            terminator.span = active_span_;
            terminator.operands.push_back(value->id);
            for (std::size_t i = 0; i < statement.cases.size(); ++i) {
                terminator.successors.push_back({ next_edge_++, targets[i], MirEdgeKind::Variant,
                    statement.cases[i].variant, { }, statement.span });
            }
            mir_.blocks[current_].terminator = std::move(terminator);
            for (std::size_t i = 0; i < statement.cases.size(); ++i) {
                current_ = targets[i];
                enter_scope();
                mir_.blocks[current_].scope_depth = static_cast<std::uint32_t>(scopes_.size() - 1);
                const auto &clause = statement.cases[i];
                if (clause.binding.has_value()) {
                    const auto binding = *clause.binding;
                    const auto slot
                        = make_slot(LocationRootKind::Local, binding.declaration, binding.type);
                    slots_by_declaration_.emplace(binding.declaration, slot);
                    scopes_.back().push_back(slot);
                    const auto payload
                        = emit(MirOpcode::Read, binding.type, { }, { value->id }, { source_slot });
                    mir_.blocks[current_].instructions.back().variant = clause.variant;
                    emit(MirOpcode::Initialize, binding.type, { }, { payload->id }, { }, slot,
                        false);
                }
                lower_statements(clause.body, false);
                leave_scope();
                branch_to(merge);
            }
            current_ = merge;
            return;
        }
        if (statement.kind == HIRStatementKind::Break
            || statement.kind == HIRStatementKind::Continue) {
            assert(!loops_.empty());
            const auto kind = statement.kind == HIRStatementKind::Break ? MirEdgeKind::Break
                                                                        : MirEdgeKind::Continue;
            cleanup_scopes(loops_.back().scope_depth);
            branch_to(
                kind == MirEdgeKind::Break ? loops_.back().exit : loops_.back().condition, kind);
        }
    }

    MirEdge edge(BlockId target, MirEdgeKind kind = MirEdgeKind::Normal)
    {
        return { next_edge_++, target, kind, std::nullopt, { }, active_span_ };
    }

    void terminate_panic()
    {
        MirTerminator terminator;
        terminator.kind = MirTerminatorKind::Panic;
        terminator.span = active_span_;
        mir_.blocks[current_].terminator = std::move(terminator);
    }

    BlockId new_block()
    {
        const auto id = static_cast<BlockId>(mir_.blocks.size());
        mir_.blocks.push_back(MirBlock { .id = id,
            .scope_depth = static_cast<std::uint32_t>(scopes_.empty() ? 0 : scopes_.size() - 1),
            .span = active_span_,
            .parameters = { } });
        return id;
    }

    void branch_to(BlockId target, MirEdgeKind kind = MirEdgeKind::Normal,
        std::vector<ValueId> arguments = { })
    {
        if (current_ != 0 && !mir_.blocks[current_].effect_completion_entry
            && (mir_.blocks[current_].instructions.empty()
                || mir_.blocks[current_].instructions.back().opcode != MirOpcode::HandleEnd)) {
            bool reachable = false;
            for (const auto &block : mir_.blocks) {
                for (const auto &instruction : block.instructions)
                    for (const auto &clause : instruction.catch_clauses)
                        reachable |= clause.target == current_;
                if (!block.terminator.has_value())
                    continue;
                for (const auto &successor : block.terminator->successors)
                    if (successor.target == current_) {
                        reachable = true;
                        break;
                    }
                if (reachable)
                    break;
            }
            if (!reachable)
                return;
        }
        if (mir_.blocks[current_].terminator.has_value()) {
            return;
        }
        MirTerminator terminator;
        terminator.kind = MirTerminatorKind::Branch;
        terminator.span = active_span_;
        auto successor = edge(target, kind);
        successor.arguments = std::move(arguments);
        terminator.successors.push_back(std::move(successor));
        mir_.blocks[current_].terminator = std::move(terminator);
    }
};

} // namespace

namespace {

class HIRBuilder {
public:
    HIRBuilder(HIRTypeTable types, const std::vector<SourceFile> &files,
        const CheckedExpressions &facts, const SourceBindings &symbols,
        const std::vector<CheckedEffectDispatch> &dispatches,
        const std::vector<CheckedCatchDispatch> &catch_dispatches,
        const std::vector<CheckedFunctionInstance> &instances,
        const std::unordered_map<const FuncDecl *, ConstraintSet> &constraints, bool test_mode)
        : files_(files)
        , facts_(&facts)
        , signature_facts_(facts)
        , symbols_(symbols)
        , dispatches_(dispatches)
        , catch_dispatches_(catch_dispatches)
        , instances_(instances)
        , constraints_(constraints)
    {
        program_.instances = symbols.instances;
        program_.test_mode = test_mode;
        program_.types = std::move(types);
    }

    HIRProgram build()
    {
        register_core_types();
        predeclare();
        next_closure_ = static_cast<FunctionId>(
            symbols_.functions.size() + dispatches_.size() + instances_.size());
        program_.types.complete_instances();
        for (TypeId type = 0; type < program_.types.records.size(); ++type)
            register_type(type);
        for (std::size_t file = 0; file < files_.size(); ++file) {
            for (std::size_t index = 0; index < files_[file].declarations.size(); ++index) {
                if (const auto *function
                    = std::get_if<FuncDecl>(&files_[file].declarations[index].value)) {
                    if (!function->is_control && !facts_->deferred_functions.contains(function)
                        && !std::ranges::contains(function->generic_parameter_packs, true)
                        && (function->parameters.empty() || !function->parameters.back().variadic))
                        build_function(*function, function_ids_.at(function), file);
                }
            }
        }
        const auto *ordinary_facts = facts_;
        for (std::size_t i = 0; i < dispatches_.size(); ++i) {
            facts_ = &dispatches_[i].body;
            build_dispatch(dispatches_[i], static_cast<FunctionId>(symbols_.functions.size() + i));
        }
        for (std::size_t i = 0; i < instances_.size(); ++i) {
            const auto &instance = instances_[i];
            // Open pack shapes only discover dependencies for conditional functions.
            if (ordinary_facts->deferred_functions.contains(instance.function)
                && instance.specialization_arguments.empty())
                continue;
            facts_ = &instance.body;
            build_function(*instance.function,
                static_cast<FunctionId>(symbols_.functions.size() + dispatches_.size() + i),
                instance.file, &instance);
        }
        for (auto &implementation : program_.instances.entries) {
            implementation.variadic_methods.resize(implementation.methods.size());
            for (std::size_t method = 0; method < implementation.methods.size(); ++method) {
                const auto original = implementation.methods[method];
                const auto found = function_sources_.find(original);
                if (implementation.tuple_equality || found == function_sources_.end())
                    continue;
                if (ordinary_facts->deferred_functions.contains(found->second)) {
                    auto &targets = implementation.specialized_methods[method];
                    for (std::size_t i = 0; i < instances_.size(); ++i) {
                        const auto &instance = instances_[i];
                        if (instance.function == found->second
                            && !instance.specialization_arguments.empty())
                            targets.push_back({ instance.specialization_arguments,
                                static_cast<FunctionId>(
                                    symbols_.functions.size() + dispatches_.size() + i) });
                    }
                } else if (!found->second->parameters.empty()
                    && found->second->parameters.back().variadic) {
                    const auto *source = found->second;
                    auto &shapes = implementation.variadic_methods[method].emplace();
                    for (std::size_t i = 0; i < instances_.size(); ++i)
                        if (instances_[i].function == source)
                            shapes.emplace(instances_[i].arity,
                                static_cast<FunctionId>(
                                    symbols_.functions.size() + dispatches_.size() + i));
                }
            }
        }
        facts_ = ordinary_facts;
        build_global_initializer();
        build_tuple_equality();
        for (auto &expression : program_.expressions)
            if (expression.kind == HIRExpressionKind::FunctionAddress && expression.resolved_call) {
                const auto target = std::ranges::find(
                    program_.functions, expression.resolved_call->function, &HIRFunction::id);
                if (target != program_.functions.end() && !target->external_c_abi
                    && !target->external_symbol && !target->export_symbol)
                    target->closure = true;
            }
        program_.types.complete_instances();
        finalize_semantic_operands();
        for (auto &function : program_.functions)
            symbols_.append_bounds(
                function.constraints, function.generic_parameters, program_.types);
        return std::move(program_);
    }

private:
    TypeId register_type(TypeId id)
    {
        const auto resolved = program_.types.records[id];
        populate_effect_methods(id, resolved);
        return id;
    }

    [[nodiscard]] std::optional<TypeId> dereferenced_type(TypeId type)
    {
        std::unordered_set<TypeId> seen;
        while (type < program_.types.records.size() && seen.insert(type).second) {
            const auto &record = program_.types.records[type];
            if (record.declaration_kind != TypeDecl::Kind::Alias || !record.underlying.has_value())
                break;
            type = *record.underlying;
        }
        if (type >= program_.types.records.size())
            return std::nullopt;
        const auto &pointer = program_.types.records[type];
        if (pointer.kind != HIRType::Kind::Pointer)
            return std::nullopt;
        if (pointer.name.empty() && pointer.arguments.size() == 1)
            return register_type(pointer.arguments.front().type_id());
        HIRType pointee = pointer;
        pointee.kind = HIRType::Kind::Named;
        return register_type(program_.types.intern(pointee));
    }

    void populate_effect_methods(TypeId id, const HIRType &effect_type)
    {
        if (effect_type.kind != HIRType::Kind::Named)
            return;
        const auto found = effect_declarations_by_name_.find(effect_type.effect_declaration);
        if (found == effect_declarations_by_name_.end())
            return;
        if (!program_.types.records[id].interface_methods.empty())
            return;
        const auto &effect = *found->second;
        TypeSubstitution substitution(
            program_.types, symbols_.parameters.at(&effect), effect_type.arguments);
        std::vector<HIRInterfaceMethod> methods;
        for (const auto &operation : effect.operations) {
            HIRInterfaceMethod method;
            method.name = operation.name;
            method.is_suspending = operation.is_suspending;
            method.span = operation.span;
            for (const auto id : symbols_.parameters.at(&operation)) {
                auto parameter = symbols_.generic_parameters.at(id);
                if (parameter.constant_type)
                    parameter.constant_type = substitution.apply(*parameter.constant_type);
                method.generic_parameters.push_back(parameter);
            }
            symbols_.append_bounds(method.constraints, method.generic_parameters, program_.types);
            method.constraints.substitute(program_.types, substitution);
            for (const auto &parameter : operation.parameters) {
                const auto substituted
                    = substitution.apply(signature_facts_.parameter_value_types.at(&parameter));
                method.parameter_types.push_back(register_type(substituted));
                method.variadic.push_back(parameter.variadic);
            }
            if (operation.return_type.has_value()) {
                const auto substituted = substitution.apply(
                    signature_facts_.checked_type_expressions.at(&*operation.return_type));
                method.return_type = register_type(substituted);
            }
            methods.push_back(std::move(method));
        }
        program_.types.records[id].interface_methods = std::move(methods);
    }

    void register_core_types()
    {
        const auto &core = core_declarations();
        for (const auto &source_declaration : core) {
            HIRType core_type;
            core_type.kind = HIRType::Kind::Named;
            core_type.name = source_declaration.name;
            core_type.symbol = symbols_.id(&source_declaration);
            const auto type = register_type(program_.types.intern(core_type));
            if (types_by_name_.contains(source_declaration.name))
                continue;
            auto definition = program_.types.records[type];
            definition.declaration_kind = source_declaration.kind;
            const auto *primitive = core_primitive(source_declaration);
            definition.parameters = { };
            if (primitive != nullptr && !definition.layout) {
                definition.layout = primitive->layout;
            }
            const auto declaration_id = add_declaration(
                HIRDeclarationKind::Type, source_declaration.name, type, std::nullopt, { });
            definition.declaration = declaration_id;
            program_.types.define(std::move(definition));
            types_by_name_.insert_or_assign(source_declaration.name, declaration_id);
        }
    }

    const std::vector<SourceFile> &files_;
    const CheckedExpressions *facts_;
    const CheckedExpressions &signature_facts_;
    const SourceBindings &symbols_;
    const std::vector<CheckedEffectDispatch> &dispatches_;
    const std::vector<CheckedCatchDispatch> &catch_dispatches_;
    const std::vector<CheckedFunctionInstance> &instances_;
    const std::unordered_map<const FuncDecl *, ConstraintSet> &constraints_;
    std::unordered_map<SymbolId, const EffectDecl *> effect_declarations_by_name_;
    HIRProgram program_;
    std::unordered_map<const FuncDecl *, DeclarationId> function_declarations_;
    std::unordered_map<const VarDecl *, DeclarationId> global_declarations_;
    std::unordered_map<const FuncDecl *, FunctionId> function_ids_;
    std::unordered_map<FunctionId, const FuncDecl *> function_sources_;
    std::unordered_map<const TypeDecl *, DeclarationId> type_declarations_;
    std::unordered_map<const FieldDecl *, DeclarationId> field_declarations_;
    std::unordered_map<const VariantDecl *, DeclarationId> variant_declarations_;
    std::unordered_map<std::string, DeclarationId> types_by_name_;
    std::unordered_map<std::string, DeclarationId> values_by_name_;
    std::unordered_map<TypeId, FunctionId> print_functions_;
    std::vector<std::unordered_map<std::string, DeclarationId>> scopes_;
    DeclarationId current_function_declaration_ = 0;
    FunctionId next_closure_ = 0;
    std::size_t current_file_ = 0;

    [[nodiscard]] const HIRDeclaration *find_declaration(DeclarationId id) const
    {
        return id < program_.declarations.size() ? &program_.declarations[id] : nullptr;
    }

    std::optional<HIRLocationPath> location_for(NodeId id)
    {
        if (id >= program_.expressions.size())
            return std::nullopt;
        auto &expression = program_.expressions[id];
        if (expression.location.has_value())
            return expression.location;
        if (expression.kind == HIRExpressionKind::Read && expression.declaration.has_value()
            && expression.operand.has_value()) {
            auto base = location_for(*expression.operand);
            const auto *field = find_declaration(*expression.declaration);
            if (!base.has_value() || field == nullptr)
                return std::nullopt;
            base->projections.push_back(
                { HIRLocationProjection::Kind::Field, field->id, std::nullopt });
            base->result_type = expression.type;
            expression.location = *base;
            return expression.location;
        }
        if (expression.kind == HIRExpressionKind::Read && expression.declaration.has_value()) {
            const auto *declaration = find_declaration(*expression.declaration);
            if (declaration == nullptr || declaration->kind == HIRDeclarationKind::Field
                || declaration->kind == HIRDeclarationKind::Variant)
                return std::nullopt;
            HIRLocationRoot::Kind root = declaration->kind == HIRDeclarationKind::Global
                ? HIRLocationRoot::Kind::Global
                : HIRLocationRoot::Kind::Local;
            if (declaration->kind == HIRDeclarationKind::Parameter) {
                root = HIRLocationRoot::Kind::Parameter;
                for (const auto &function : program_.functions) {
                    if (function.receiver.has_value()
                        && function.receiver->declaration == declaration->id) {
                        root = HIRLocationRoot::Kind::Receiver;
                        break;
                    }
                }
            }
            expression.location = HIRLocationPath { HIRLocationRoot { root, declaration->id,
                                                        std::nullopt, std::nullopt },
                { }, declaration->type, declaration->type };
            expression.location->read_only = declaration->read_only;
            return expression.location;
        }
        if (expression.kind == HIRExpressionKind::Dereference && expression.operand.has_value()) {
            HIRLocationPath path;
            path.root.kind = HIRLocationRoot::Kind::Indirect;
            path.root.pointer_value = expression.operand;
            path.root_type = expression.type;
            path.result_type = expression.type;
            path.read_only = program_.types
                                 .records[program_.types.resolve_alias(
                                     program_.expressions[*expression.operand].type)]
                                 .read_only;
            expression.location = path;
            return path;
        }
        if (expression.kind == HIRExpressionKind::Index && expression.operand
            && expression.tuple_index) {
            auto base = location_for(*expression.operand);
            if (!base)
                return std::nullopt;
            base->projections.push_back({ HIRLocationProjection::Kind::TupleElement,
                static_cast<DeclarationId>(*expression.tuple_index), std::nullopt });
            base->result_type = expression.type;
            expression.location = *base;
            return base;
        }
        if (expression.kind == HIRExpressionKind::Index && expression.operand.has_value()
            && expression.index.has_value()) {
            auto base = location_for(*expression.operand);
            if (!base.has_value())
                return std::nullopt;
            const auto &aggregate = program_.types.records[program_.types.resolve_alias(
                program_.expressions[*expression.operand].type)];
            if (aggregate.kind == HIRType::Kind::Slice)
                base->read_only = aggregate.read_only;
            base->projections.push_back(
                { HIRLocationProjection::Kind::Index, 0, expression.index });
            base->result_type = expression.type;
            expression.location = *base;
            return expression.location;
        }
        if (expression.category == HIRValueCategory::Never || expression.tuple_index
            || (expression.kind == HIRExpressionKind::Read && expression.declaration))
            return std::nullopt;
        expression.location = HIRLocationPath { HIRLocationRoot { HIRLocationRoot::Kind::Temporary,
                                                    std::nullopt, id, std::nullopt },
            { }, expression.type, expression.type };
        return expression.location;
    }

    void finalize_semantic_operands()
    {
        for (const auto &expression : program_.expressions)
            if (expression.kind == HIRExpressionKind::AddressOf && expression.operand)
                program_.expressions[*expression.operand].category = HIRValueCategory::Location;
        for (NodeId id = 0; id < program_.expressions.size(); ++id) {
            auto &expression = program_.expressions[id];
            if (expression.category == HIRValueCategory::Location || expression.tuple_index
                || (expression.kind == HIRExpressionKind::Read && expression.operand
                    && expression.declaration)) {
                if (auto path = location_for(id); path.has_value()) {
                    expression.location->result_type = expression.type;
                }
            }
        }
    }

    DeclarationId add_declaration(HIRDeclarationKind kind, std::string name, TypeId type,
        std::optional<DeclarationId> parent = std::nullopt, SourceSpan span = { },
        bool read_only = false, std::optional<std::uint64_t> declared_alignment = std::nullopt)
    {
        const auto id = static_cast<DeclarationId>(program_.declarations.size());
        span.file_index = current_file_;
        program_.declarations.push_back({ id, kind, std::move(name), current_file_, parent, type,
            span, read_only, declared_alignment });
        return id;
    }

    // Present the intrinsic through the same closure ABI used by ordinary functions.
    FunctionId print_function(TypeId function_type, SourceSpan span)
    {
        function_type = program_.types.resolve_alias(function_type);
        if (const auto found = print_functions_.find(function_type);
            found != print_functions_.end())
            return found->second;
        const auto &signature = program_.types.records[function_type];
        const auto result_type = signature.arguments.front().type_id();
        const auto parameter_type = signature.arguments[1].type_id();

        HIRFunction function;
        function.id = next_closure_++;
        function.closure = true;
        function.name = "$builtin.print";
        function.file_index = current_file_;
        function.span = span;
        function.return_type = result_type;
        function.effect_bounds = signature.function_effects;
        function.declaration = add_declaration(
            HIRDeclarationKind::Function, function.name, result_type, std::nullopt, span);
        const auto parameter = add_declaration(
            HIRDeclarationKind::Parameter, "$value", parameter_type, function.declaration, span);
        function.parameters.push_back({ parameter, "$value", parameter_type, span });

        HIRExpression read;
        read.id = static_cast<NodeId>(program_.expressions.size());
        read.span = span;
        read.kind = HIRExpressionKind::Read;
        read.type = parameter_type;
        read.category = HIRValueCategory::Location;
        read.declaration = parameter;
        program_.expressions.push_back(std::move(read));
        const auto value = static_cast<NodeId>(program_.expressions.size() - 1);

        HIRExpression print;
        print.id = static_cast<NodeId>(program_.expressions.size());
        print.span = span;
        print.kind = HIRExpressionKind::Print;
        print.type = result_type;
        print.intrinsic = HIRIntrinsic::Print;
        print.operand = value;
        print.arguments.push_back({ value, parameter_type });
        program_.expressions.push_back(std::move(print));
        const auto output = static_cast<NodeId>(program_.expressions.size() - 1);

        HIRStatement statement;
        statement.id = static_cast<NodeId>(program_.statements.size());
        statement.kind = HIRStatementKind::Expression;
        statement.expression = output;
        statement.span = span;
        function.body.push_back(statement.id);
        program_.statements.push_back(std::move(statement));

        const auto id = function.id;
        program_.functions.push_back(std::move(function));
        print_functions_.emplace(function_type, id);
        return id;
    }

    void predeclare()
    {
        for (const auto &file : files_) {
            for (const auto &top : file.declarations) {
                if (const auto *effect = std::get_if<EffectDecl>(&top.value)) {
                    effect_declarations_by_name_.insert_or_assign(symbols_.id(effect), effect);
                }
            }
        }
        for (std::size_t file = 0; file < files_.size(); ++file) {
            current_file_ = file;
            for (const auto &top : files_[file].declarations) {
                if (const auto *global = std::get_if<VarDecl>(&top.value); global
                    && (global->kind != VarDecl::Kind::Const
                        || facts_->constant_binding_types.contains(global))) {
                    const auto &binding = *global;
                    const auto type = register_type(global->kind != VarDecl::Kind::Const
                            ? facts_->global_types.at(global)
                            : facts_->constant_binding_types.at(global));
                    global_declarations_.emplace(global,
                        add_declaration(HIRDeclarationKind::Global, binding.name, type,
                            std::nullopt, binding.span, global->kind != VarDecl::Kind::Var,
                            facts_->object_alignments.contains(global)
                                ? facts_->object_alignments.at(global)
                                : std::nullopt));
                } else if (const auto *type = std::get_if<TypeDecl>(&top.value)) {
                    HIRType declared_type;
                    declared_type.kind = HIRType::Kind::Named;
                    declared_type.name = type->name;
                    declared_type.span = type->span;
                    declared_type.symbol = symbols_.id(type);
                    const auto type_id = register_type(program_.types.intern(declared_type));
                    auto definition = program_.types.records[type_id];
                    const auto declaration = add_declaration(
                        HIRDeclarationKind::Type, type->name, type_id, std::nullopt, type->span);
                    type_declarations_.emplace(type, declaration);
                    definition.declaration = declaration;
                    types_by_name_.insert_or_assign(type->name, declaration);
                    definition.fields.clear();
                    definition.variants.clear();
                    definition.interface_methods.clear();
                    definition.embedded_interfaces.clear();
                    definition.layout.reset();
                    definition.declaration_kind = type->kind;
                    definition.c_layout = type->c_layout;
                    definition.declared_alignment = facts_->declaration_alignments.contains(type)
                        ? facts_->declaration_alignments.at(type)
                        : std::nullopt;
                    definition.declared_alignment_expression
                        = facts_->declaration_alignment_expressions.contains(type)
                        ? facts_->declaration_alignment_expressions.at(type)
                        : nullptr;
                    definition.span = type->span;
                    definition.span.file_index = current_file_;
                    if (definition.underlying)
                        definition.underlying = register_type(*definition.underlying);
                    if (definition.enum_underlying)
                        definition.enum_underlying = register_type(*definition.enum_underlying);
                    for (const auto &field : type->fields) {
                        const auto field_type
                            = register_type(facts_->checked_type_expressions.at(&field.type));
                        auto field_span = field.span;
                        field_span.file_index = current_file_;
                        const auto field_id = add_declaration(HIRDeclarationKind::Field, field.name,
                            field_type, declaration, field_span, false,
                            facts_->field_alignments.contains(&field)
                                ? facts_->field_alignments.at(&field)
                                : std::nullopt);
                        field_declarations_.emplace(&field, field_id);
                        definition.fields.push_back(
                            { field_id, field.name, field_type, field.is_private,
                                facts_->field_alignments.contains(&field)
                                    ? facts_->field_alignments.at(&field)
                                    : std::nullopt,
                                facts_->field_alignment_expressions.contains(&field)
                                    ? facts_->field_alignment_expressions.at(&field)
                                    : nullptr,
                                field_span });
                    }
                    for (const auto &variant : type->variants) {
                        auto variant_span = variant.span;
                        variant_span.file_index = current_file_;
                        const auto payload = variant.payload.has_value()
                            ? std::optional<TypeId> { register_type(
                                  facts_->checked_type_expressions.at(&*variant.payload)) }
                            : std::nullopt;
                        const auto variant_id = add_declaration(HIRDeclarationKind::Variant,
                            variant.name, payload.value_or(type_id), declaration, variant_span);
                        variant_declarations_.insert_or_assign(&variant, variant_id);
                        std::optional<ConstantExpression> value;
                        if (const auto found = facts_->enum_variant_values.find(&variant);
                            found != facts_->enum_variant_values.end())
                            value = found->second;
                        definition.variants.push_back(
                            { variant_id, variant.name, payload, std::move(value), variant_span });
                    }
                    for (const auto &method : type->interface_methods) {
                        HIRInterfaceMethod lowered_method;
                        lowered_method.name = method.name;
                        lowered_method.is_suspending = method.is_suspending;
                        lowered_method.span = method.span;
                        for (const auto id : symbols_.parameters.at(&method))
                            lowered_method.generic_parameters.push_back(
                                symbols_.generic_parameters.at(id));
                        symbols_.append_bounds(lowered_method.constraints,
                            lowered_method.generic_parameters, program_.types);
                        for (const auto &parameter : method.parameters) {
                            lowered_method.parameter_types.push_back(register_type(
                                facts_->checked_type_expressions.at(&parameter.type)));
                            lowered_method.variadic.push_back(parameter.variadic);
                        }
                        if (method.return_type.has_value()) {
                            lowered_method.return_type = register_type(
                                facts_->checked_type_expressions.at(&*method.return_type));
                        }
                        if (method.uses)
                            for (const auto &effect : *method.uses)
                                lowered_method.uses_bounds.push_back(
                                    register_type(facts_->checked_type_expressions.at(&effect)));
                        definition.interface_methods.push_back(std::move(lowered_method));
                    }
                    for (const auto &embedded : type->embedded_interfaces) {
                        definition.embedded_interfaces.push_back(
                            register_type(facts_->checked_type_expressions.at(&embedded)));
                    }
                    program_.types.define(std::move(definition));
                } else if (const auto *function_pointer = std::get_if<FuncDecl>(&top.value)) {
                    const auto &function = *function_pointer;
                    const auto function_id = symbols_.functions.at(&function);
                    assert(!function.owner_target() || !function.return_type.has_value()
                        || facts_->checked_type_expressions.contains(&*function.return_type));
                    const auto return_type = function.return_type.has_value()
                        ? register_type(facts_->checked_type_expressions.at(&*function.return_type))
                        : register_type(program_.types.intern([] {
                              HIRType unit;
                              unit.kind = HIRType::Kind::Tuple;
                              return unit;
                          }()));
                    const auto declaration = add_declaration(HIRDeclarationKind::Function,
                        function.name, return_type, std::nullopt, function.span);
                    function_declarations_.emplace(&function, declaration);
                    function_ids_.emplace(&function, function_id);
                    function_sources_.emplace(function_id, &function);
                }
            }
        }
        for (const auto &[function, function_id] : symbols_.functions) {
            if (function_declarations_.contains(function))
                continue;
            const auto return_type = function->return_type.has_value()
                ? register_type(
                      signature_facts_.checked_type_expressions.at(&*function->return_type))
                : register_type(program_.types.intern([] {
                      HIRType unit;
                      unit.kind = HIRType::Kind::Tuple;
                      return unit;
                  }()));
            const auto declaration = add_declaration(HIRDeclarationKind::Function, function->name,
                return_type, std::nullopt, function->span);
            function_declarations_.emplace(function, declaration);
            function_ids_.emplace(function, function_id);
            function_sources_.emplace(function_id, function);
        }
    }

    HIRParameter add_parameter(const Parameter &parameter, HIRDeclarationKind kind)
    {
        const auto type = register_type(facts_->parameter_value_types.at(&parameter));
        const auto declaration = add_declaration(
            kind, parameter.name, type, current_function_declaration_, parameter.span);
        scopes_.back().emplace(parameter.name, declaration);
        auto span = parameter.span;
        span.file_index = current_file_;
        return { declaration, parameter.name, type, span };
    }

    std::unordered_map<const Parameter *, std::vector<HIRParameter>> parameter_packs_;

    void append_parameters(const Parameter &parameter, std::vector<HIRParameter> &result)
    {
        if (!parameter.variadic) {
            result.emplace_back(add_parameter(parameter, HIRDeclarationKind::Parameter));
            return;
        }
        auto &pack = parameter_packs_[&parameter];
        for (const auto type : facts_->parameter_packs.at(&parameter)) {
            const auto name = std::format("{}${}", parameter.name, pack.size());
            const auto declaration = add_declaration(HIRDeclarationKind::Parameter, name,
                register_type(type), current_function_declaration_, parameter.span);
            auto span = parameter.span;
            span.file_index = current_file_;
            pack.emplace_back(HIRParameter { declaration, name, type, span });
            result.emplace_back(pack.back());
        }
    }

    NodeId read_pack_element(const Parameter &parameter, std::size_t index, SourceSpan span)
    {
        const auto &element = parameter_packs_.at(&parameter).at(index);
        HIRExpression read;
        read.id = static_cast<NodeId>(program_.expressions.size());
        read.kind = HIRExpressionKind::Read;
        read.type = element.type;
        read.declaration = element.declaration;
        read.category = HIRValueCategory::Location;
        read.span = span;
        read.span.file_index = current_file_;
        program_.expressions.emplace_back(std::move(read));
        return static_cast<NodeId>(program_.expressions.size() - 1);
    }

    void build_global_initializer()
    {
        if (!facts_->global_initializer)
            return;
        HIRType unit;
        unit.kind = HIRType::Kind::Tuple;
        HIRFunction function;
        function.id = *facts_->global_initializer;
        function.name = "__global_init";
        function.role = FunctionRole::Initializer;
        function.return_type = program_.types.intern(unit);
        function.declaration = add_declaration(
            HIRDeclarationKind::Function, function.name, function.return_type, std::nullopt, { });
        current_function_declaration_ = function.declaration;
        scopes_ = { { } };
        for (std::size_t file = 0; file < files_.size(); ++file) {
            current_file_ = file;
            for (const auto &top : files_[file].declarations) {
                const auto *source = std::get_if<VarDecl>(&top.value);
                if (source == nullptr || source->kind != VarDecl::Kind::Const
                    || !facts_->constant_binding_types.contains(source))
                    continue;
                const auto declaration = global_declarations_.at(source);
                const auto *target = find_declaration(declaration);
                HIRExpression location;
                location.id = static_cast<NodeId>(program_.expressions.size());
                location.kind = HIRExpressionKind::Read;
                location.category = HIRValueCategory::Location;
                location.type = target->type;
                location.declaration = declaration;
                location.span = target->span;
                const auto left = location.id;
                const auto type = location.type;
                const auto span = location.span;
                program_.expressions.push_back(std::move(location));
                const auto right = build_constant_expression(
                    facts_->constant_binding_values.at(source), type, source->span);
                HIRStatement assignment;
                assignment.id = static_cast<NodeId>(program_.statements.size());
                assignment.kind = HIRStatementKind::Assignment;
                assignment.is_initialization = true;
                assignment.expression = left;
                assignment.second_expression = right;
                assignment.span = span;
                function.body.push_back(assignment.id);
                program_.statements.push_back(std::move(assignment));
            }
        }
        for (const auto *global : facts_->global_initialization_order) {
            const auto &source = *global;
            if (!source.expression)
                continue;
            const auto declaration = global_declarations_.at(global);
            const auto *target = find_declaration(declaration);
            current_file_ = target->file_index;
            HIRExpression location;
            location.id = static_cast<NodeId>(program_.expressions.size());
            location.kind = HIRExpressionKind::Read;
            location.category = HIRValueCategory::Location;
            location.type = target->type;
            location.declaration = declaration;
            location.span = target->span;
            const auto left = location.id;
            const auto type = location.type;
            const auto span = location.span;
            program_.expressions.push_back(std::move(location));
            const auto right = build_expression(*source.expression, type);
            HIRStatement assignment;
            assignment.id = static_cast<NodeId>(program_.statements.size());
            assignment.kind = HIRStatementKind::Assignment;
            assignment.is_initialization = true;
            assignment.expression = left;
            assignment.second_expression = right;
            assignment.span = span;
            function.body.push_back(assignment.id);
            program_.statements.push_back(std::move(assignment));
        }
        program_.functions.push_back(std::move(function));
        scopes_.clear();
    }

    void append_completion(std::vector<NodeId> &body, std::optional<NodeId> value, SourceSpan span)
    {
        HIRStatement completion;
        completion.id = static_cast<NodeId>(program_.statements.size());
        completion.kind = HIRStatementKind::Complete;
        completion.expression = value;
        completion.span = span;
        body.push_back(completion.id);
        program_.statements.push_back(std::move(completion));
    }

    void complete_body(std::vector<NodeId> &body, TypeId result, SourceSpan span)
    {
        if (!body.empty() && program_.statements[body.back()].kind == HIRStatementKind::Expression)
            program_.statements[body.back()].kind = HIRStatementKind::Complete;
        else if (is_unit_type(program_.types.records[program_.types.resolve_alias(result)]))
            append_completion(body, std::nullopt, span);
    }

    void build_function(const FuncDecl &function, FunctionId function_id, std::size_t file,
        const CheckedFunctionInstance *instance = nullptr)
    {
        current_file_ = file;
        current_function_declaration_ = instance
            ? add_declaration(HIRDeclarationKind::Function, function.name + "$pack",
                  function.return_type
                      ? facts_->checked_type_expressions.at(&*function.return_type)
                      : program_.types.intern(HIRType { .kind = HIRType::Kind::Tuple }),
                  std::nullopt, function.span)
            : function_declarations_.at(&function);
        scopes_.clear();
        parameter_packs_.clear();
        scopes_.emplace_back();
        HIRFunction typed;
        typed.id = function_id;
        typed.declaration = current_function_declaration_;
        typed.file_index = file;
        typed.name = function.name;
        for (const auto id : symbols_.parameters.at(&function))
            typed.generic_parameters.push_back(symbols_.generic_parameters.at(id));
        if (const auto found = constraints_.find(&function); found != constraints_.end())
            typed.constraints = found->second;

        if (instance) {
            typed.name += "$pack" + std::to_string(instance->arity);
            typed.generic_parameters = instance->parameters;
            typed.constraints = instance->constraints;
        }
        typed.is_private = function.is_private;
        typed.role = function.role;
        typed.test_origin = function.test_origin;
        typed.external_symbol = function.external_symbol;
        typed.export_symbol = function.export_symbol;
        typed.external_c_abi = function.external_c_abi;
        typed.c_variadic = function.c_variadic;
        typed.span = function.span;
        typed.span.file_index = file;
        typed.return_type = function.return_type.has_value()
            ? register_type(facts_->checked_type_expressions.at(&*function.return_type))
            : register_type(program_.types.intern([] {
                  HIRType unit;
                  unit.kind = HIRType::Kind::Tuple;
                  return unit;
              }()));
        if (function.uses.has_value())
            for (const auto &effect : *function.uses)
                typed.effect_bounds.push_back(
                    register_type(facts_->checked_type_expressions.at(&effect)));
        if (const auto inferred = facts_->inferred_function_effect_bounds.find(&function);
            inferred != facts_->inferred_function_effect_bounds.end()) {
            for (const auto effect : inferred->second.uses)
                typed.effect_bounds.push_back(register_type(effect));
        }
        for (const auto &parameter : function.parameters) {
            if (symbols_.constant_parameters.contains(&parameter))
                continue;
            append_parameters(parameter, typed.parameters);
        }
        if (!function.external_symbol) {
            typed.body = build_statements(function.body, false);
            if (typed.role == FunctionRole::Handler)
                complete_body(typed.body, typed.return_type, typed.span);
        }
        program_.functions.push_back(std::move(typed));
        scopes_.clear();
    }

    void build_dispatch(const CheckedEffectDispatch &dispatch, FunctionId id)
    {
        const auto &source = *dispatch.function;
        current_file_ = dispatch.file;
        current_function_declaration_ = add_declaration(HIRDeclarationKind::Function,
            source.name + "$dispatch", register_type(dispatch.result), std::nullopt, source.span);
        scopes_.clear();
        parameter_packs_.clear();
        scopes_.emplace_back();
        HIRFunction function;
        function.id = id;
        function.declaration = current_function_declaration_;
        function.name = source.name + "$dispatch";
        function.file_index = dispatch.file;
        function.return_type = register_type(dispatch.result);
        function.role = FunctionRole::Handler;
        function.is_private = true;
        function.span = source.span;
        function.span.file_index = dispatch.file;
        function.generic_parameters = dispatch.generic_parameters;
        function.constraints = dispatch.constraints;
        function.receiver = add_parameter(source.parameters.front(), HIRDeclarationKind::Parameter);
        for (std::size_t p = 1; p < source.parameters.size(); ++p)
            append_parameters(source.parameters[p], function.parameters);
        if (source.is_control) {
            function.body = build_statements(source.body, false);
            complete_body(function.body, function.return_type, function.span);
        } else {
            const auto append = [&](HIRExpression expression) {
                expression.id = static_cast<NodeId>(program_.expressions.size());
                expression.span = function.span;
                program_.expressions.push_back(std::move(expression));
                return static_cast<NodeId>(program_.expressions.size() - 1);
            };
            HIRExpression call;
            call.kind = HIRExpressionKind::Call;
            call.type = source.return_type
                ? register_type(facts_->checked_type_expressions.at(&*source.return_type))
                : register_type(program_.types.intern([] {
                      HIRType type;
                      type.kind = HIRType::Kind::Tuple;
                      return type;
                  }()));
            if (!dispatch.adapter)
                call.resolved_call = HIRCallTarget { HIRCallTarget::Kind::Function, std::nullopt,
                    dispatch.function_instance
                        ? static_cast<FunctionId>(symbols_.functions.size() + dispatches_.size()
                              + *dispatch.function_instance)
                        : function_ids_.at(&source),
                    dispatch.function_instance ? dispatch.call_arguments : dispatch.arguments };
            const auto add_argument = [&](const HIRParameter &parameter) {
                HIRExpression read;
                read.kind = HIRExpressionKind::Read;
                read.type = parameter.type;
                read.declaration = parameter.declaration;
                read.category = HIRValueCategory::Location;
                call.arguments.push_back({ append(std::move(read)), parameter.type });
            };
            if (dispatch.adapter) {
                call.kind = HIRExpressionKind::IndirectCall;
                HIRExpression read;
                read.kind = HIRExpressionKind::Read;
                read.type = function.receiver->type;
                read.declaration = function.receiver->declaration;
                read.category = HIRValueCategory::Location;
                call.operand = append(std::move(read));
            } else
                add_argument(*function.receiver);
            for (const auto &parameter : function.parameters)
                add_argument(parameter);
            const auto call_id = append(std::move(call));
            const bool unit
                = is_unit_type(program_.types.records[program_.expressions[call_id].type]);
            if (unit) {
                HIRStatement statement;
                statement.kind = HIRStatementKind::Expression;
                statement.expression = call_id;
                statement.span = function.span;
                function.body.push_back(static_cast<NodeId>(program_.statements.size()));
                program_.statements.push_back(std::move(statement));
            }
            HIRExpression resume;
            resume.kind = HIRExpressionKind::Resume;
            resume.type = function.return_type;
            if (!unit)
                resume.operand = call_id;
            append_completion(function.body, append(std::move(resume)), function.span);
        }
        program_.functions.push_back(std::move(function));
        scopes_.clear();
    }

    std::vector<NodeId> build_statements(const std::vector<StmtPtr> &statements, bool new_scope)
    {
        if (new_scope) {
            scopes_.emplace_back();
        }
        std::vector<NodeId> result;
        for (const auto &source : statements) {
            if (const auto selected = facts_->selected_branches.find(source.get());
                selected != facts_->selected_branches.end()) {
                if (!selected->second)
                    continue;
                HIRStatement block;
                block.kind = HIRStatementKind::Block;
                block.span = source->span;
                block.span.file_index = current_file_;
                scopes_.emplace_back();
                if (const auto payload = facts_->selected_payloads.find(source.get());
                    payload != facts_->selected_payloads.end()) {
                    const auto &[pattern, value] = payload->second;
                    const auto type = facts_->resolved_pattern_payloads.at(pattern);
                    HIRStatement local;
                    local.kind = HIRStatementKind::Local;
                    local.span = pattern->span;
                    local.span.file_index = current_file_;
                    local.name = *pattern->binding;
                    local.expression = build_constant_expression(value, type, local.span);
                    const auto declaration = add_declaration(HIRDeclarationKind::Local, local.name,
                        type, current_function_declaration_, local.span);
                    scopes_.back().emplace(local.name, declaration);
                    local.binding = HIRParameter { declaration, local.name, type, local.span };
                    local.id = static_cast<NodeId>(program_.statements.size());
                    block.body.push_back(local.id);
                    program_.statements.push_back(std::move(local));
                }
                auto body = build_statements(*selected->second, false);
                block.body.insert(block.body.end(), body.begin(), body.end());
                scopes_.pop_back();
                block.id = static_cast<NodeId>(program_.statements.size());
                result.push_back(block.id);
                program_.statements.push_back(std::move(block));
                continue;
            }
            const bool materialized_const = source->declaration
                && facts_->constant_binding_types.contains(&*source->declaration);
            if (source->declaration && source->declaration->kind == VarDecl::Kind::Const
                && !materialized_const)
                continue;
            HIRStatement typed;
            typed.kind = source->kind == Stmt::Kind::Declaration ? HIRStatementKind::Local
                : source->kind == Stmt::Kind::Assignment         ? HIRStatementKind::Assignment
                : source->kind == Stmt::Kind::Block              ? HIRStatementKind::Block
                : source->kind == Stmt::Kind::Defer              ? HIRStatementKind::Defer
                : source->kind == Stmt::Kind::Expression         ? HIRStatementKind::Expression
                : source->kind == Stmt::Kind::If                 ? HIRStatementKind::If
                : source->kind == Stmt::Kind::While              ? HIRStatementKind::While
                : source->kind == Stmt::Kind::CompileTimeExpansion
                ? HIRStatementKind::CompileTimeExpansion
                : source->kind == Stmt::Kind::Switch   ? HIRStatementKind::Switch
                : source->kind == Stmt::Kind::Break    ? HIRStatementKind::Break
                : source->kind == Stmt::Kind::Continue ? HIRStatementKind::Continue
                                                       : HIRStatementKind::Return;
            if (source->pattern.has_value()) {
                typed.kind = HIRStatementKind::Switch;
                typed.is_if_case = true;
            }
            if (const auto operation = facts_->assignment_operators.find(source.get());
                operation != facts_->assignment_operators.end())
                typed.assignment_operator = operation->second;
            const auto *variable = source->declaration ? &*source->declaration : nullptr;
            const auto *expression
                = variable ? variable->expression.get() : source->expression.get();
            if (variable)
                typed.name = variable->name;
            typed.span = source->span;
            typed.span.file_index = current_file_;
            if (variable && variable->kind == VarDecl::Kind::Const && materialized_const) {
                const auto type = facts_->constant_binding_types.at(variable);
                typed.expression = build_constant_expression(
                    facts_->constant_binding_values.at(variable), type, source->span);
            } else if (expression != nullptr && !facts_->pack_references.contains(expression)
                && !facts_->unconditional_loops.contains(source.get())) {
                if (variable && variable->declared_type.has_value()) {
                    const auto type = register_type(
                        facts_->checked_type_expressions.at(&*variable->declared_type));
                    typed.expression = build_expression(*expression, type);
                } else {
                    typed.expression = build_expression(*expression);
                }
            }
            if (source->second_expression != nullptr) {
                const auto &right = *source->second_expression;
                if (source->kind == Stmt::Kind::Assignment && typed.expression.has_value()
                    && typed.assignment_operator == ScalarOperator::None) {
                    typed.second_expression
                        = build_expression(right, program_.expressions[*typed.expression].type);
                } else {
                    typed.second_expression = build_expression(right);
                }
            }
            if (variable
                && (materialized_const || variable->declared_type.has_value()
                    || typed.expression.has_value())) {
                const auto type = materialized_const ? facts_->constant_binding_types.at(variable)
                    : variable->declared_type.has_value()
                    ? register_type(facts_->checked_type_expressions.at(&*variable->declared_type))
                    : program_.expressions[*typed.expression].type;
                const auto declaration = add_declaration(HIRDeclarationKind::Local, variable->name,
                    type, current_function_declaration_, source->span,
                    variable->kind != VarDecl::Kind::Var,
                    facts_->object_alignments.contains(variable)
                        ? facts_->object_alignments.at(variable)
                        : std::nullopt);
                scopes_.back().insert_or_assign(variable->name, declaration);
                typed.binding = HIRParameter { declaration, variable->name, type,
                    { current_file_, source->span.begin_offset, source->span.end_offset } };
            }
            if ((source->kind == Stmt::Kind::If || source->kind == Stmt::Kind::While
                    || source->kind == Stmt::Kind::Block)
                && !source->pattern.has_value()) {
                typed.body = build_statements(source->body, true);
                typed.else_body = build_statements(source->else_body, true);
            }
            if (source->kind == Stmt::Kind::CompileTimeExpansion) {
                const auto expansion = facts_->compile_time_expansions.find(source.get());
                assert(expansion != facts_->compile_time_expansions.end());
                std::optional<NodeId> input_id;
                const auto pack = facts_->pack_references.find(source->expression.get());
                const Parameter *pack_parameter
                    = pack == facts_->pack_references.end() ? nullptr : pack->second;
                if (!pack_parameter) {
                    const auto tuple_type = program_.expressions[*typed.expression].type;
                    const auto input_declaration = add_declaration(HIRDeclarationKind::Local,
                        "$expansion", tuple_type, current_function_declaration_, source->span);
                    typed.expansion_input
                        = HIRParameter { input_declaration, "$expansion", tuple_type, typed.span };
                    HIRExpression input;
                    input.id = static_cast<NodeId>(program_.expressions.size());
                    input.kind = HIRExpressionKind::Read;
                    input.type = tuple_type;
                    input.category = HIRValueCategory::Location;
                    input.declaration = input_declaration;
                    input.span = typed.span;
                    input_id = input.id;
                    program_.expressions.emplace_back(std::move(input));
                }
                const auto *outer_facts = facts_;
                typed.expansion.reserve(expansion->second.size());
                for (std::size_t index = 0; index < expansion->second.size(); ++index) {
                    const auto &checked = expansion->second[index];
                    assert(checked.body);
                    facts_ = checked.body.get();
                    scopes_.emplace_back();
                    HIRCompileTimeExpansionIteration iteration;
                    const auto add_binding = [&](const std::string &name, TypeId type) {
                        if (name == "_")
                            return std::optional<HIRParameter> { };
                        const auto declaration = add_declaration(HIRDeclarationKind::Local, name,
                            register_type(type), current_function_declaration_, source->span);
                        scopes_.back().emplace(name, declaration);
                        return std::optional<HIRParameter> { HIRParameter {
                            declaration, name, register_type(type), typed.span } };
                    };
                    iteration.item = add_binding(source->expansion_item, checked.item_type);
                    if (iteration.item) {
                        iteration.item_value = pack_parameter
                            ? read_pack_element(*pack_parameter, index, typed.span)
                            : append_tuple_projection(
                                  *input_id, iteration.item->type, index, typed.span);
                    }
                    iteration.body = build_statements(source->body, true);
                    scopes_.pop_back();
                    typed.expansion.push_back(std::move(iteration));
                }
                facts_ = outer_facts;
            }
            if (source->kind == Stmt::Kind::Switch || source->pattern.has_value()) {
                const auto switch_type = typed.expression.has_value()
                    ? program_.types.records[program_.expressions[*typed.expression].type]
                    : HIRType { };
                if (source->pattern.has_value()) {
                    HIRSwitchCase clause;
                    const auto &pattern = *source->pattern;
                    const auto resolved_pattern = facts_->resolved_patterns.find(&pattern);
                    clause.variant = resolved_pattern != facts_->resolved_patterns.end()
                        ? variant_declarations_.at(resolved_pattern->second)
                        : resolve_variant(switch_type, pattern.variant);
                    clause.discard_payload = pattern.discard;
                    scopes_.emplace_back();
                    if (pattern.binding.has_value()) {
                        const auto payload_type = facts_->resolved_pattern_payloads.at(&pattern);
                        const auto declaration
                            = add_declaration(HIRDeclarationKind::Local, *pattern.binding,
                                payload_type, current_function_declaration_, pattern.span);
                        scopes_.back().emplace(*pattern.binding, declaration);
                        clause.binding = HIRParameter { declaration, *pattern.binding, payload_type,
                            { current_file_, pattern.span.begin_offset, pattern.span.end_offset } };
                    }
                    clause.body = build_statements(source->body, false);
                    scopes_.pop_back();
                    typed.cases.push_back(std::move(clause));
                } else {
                    const auto enum_type = std::find_if(program_.types.records.begin(),
                        program_.types.records.end(), [&](const HIRType &candidate) {
                            return !candidate.variants.empty()
                                && candidate.kind == HIRType::Kind::Named
                                && (switch_type.symbol != 0 ? candidate.symbol == switch_type.symbol
                                                            : candidate.name == switch_type.name);
                        });
                    std::unordered_set<DeclarationId> explicit_variants;
                    if (enum_type != program_.types.records.end())
                        for (const auto &source_case : source->cases)
                            if (source_case.pattern) {
                                const auto resolved_pattern
                                    = facts_->resolved_patterns.find(&*source_case.pattern);
                                explicit_variants.insert(
                                    resolved_pattern != facts_->resolved_patterns.end()
                                        ? variant_declarations_.at(resolved_pattern->second)
                                        : resolve_variant(
                                              switch_type, source_case.pattern->variant));
                            }
                    for (const auto &source_case : source->cases) {
                        HIRSwitchCase clause;
                        if (const auto value = facts_->switch_case_values.find(&source_case);
                            value != facts_->switch_case_values.end()) {
                            clause.value = build_constant_expression(value->second,
                                program_.types.intern(switch_type), source_case.value->span);
                            clause.body = build_statements(source_case.body, true);
                        } else if (source_case.wildcard) {
                            if (enum_type == program_.types.records.end()) {
                                clause.is_default = true;
                                clause.body = build_statements(source_case.body, true);
                                typed.cases.push_back(std::move(clause));
                            } else {
                                for (const auto &variant : enum_type->variants) {
                                    if (explicit_variants.contains(variant.declaration))
                                        continue;
                                    HIRSwitchCase fallback;
                                    fallback.variant = variant.declaration;
                                    fallback.body = build_statements(source_case.body, true);
                                    typed.cases.push_back(std::move(fallback));
                                }
                            }
                            continue;
                        } else {
                            const auto &pattern = *source_case.pattern;
                            const auto resolved_pattern = facts_->resolved_patterns.find(&pattern);
                            clause.variant = resolved_pattern != facts_->resolved_patterns.end()
                                ? variant_declarations_.at(resolved_pattern->second)
                                : resolve_variant(switch_type, pattern.variant);
                            clause.discard_payload = pattern.discard;
                            scopes_.emplace_back();
                            if (pattern.binding.has_value()) {
                                const auto payload_type
                                    = facts_->resolved_pattern_payloads.at(&pattern);
                                const auto declaration
                                    = add_declaration(HIRDeclarationKind::Local, *pattern.binding,
                                        payload_type, current_function_declaration_, pattern.span);
                                scopes_.back().emplace(*pattern.binding, declaration);
                                clause.binding
                                    = HIRParameter { declaration, *pattern.binding, payload_type,
                                          { current_file_, pattern.span.begin_offset,
                                              pattern.span.end_offset } };
                            }
                            clause.body = build_statements(source_case.body, false);
                            scopes_.pop_back();
                        }
                        typed.cases.push_back(std::move(clause));
                    }
                }
                if (source->pattern.has_value() && typed.expression.has_value()) {
                    const auto type = std::find_if(program_.types.records.begin(),
                        program_.types.records.end(), [&](const HIRType &candidate) {
                            return !candidate.variants.empty()
                                && candidate.kind == HIRType::Kind::Named
                                && (switch_type.symbol != 0 ? candidate.symbol == switch_type.symbol
                                                            : candidate.name == switch_type.name);
                        });
                    if (type != program_.types.records.end()) {
                        const auto matched = typed.cases.front().variant;
                        for (const auto &variant : type->variants) {
                            if (variant.declaration == matched)
                                continue;
                            HIRSwitchCase clause;
                            clause.variant = variant.declaration;
                            clause.body = build_statements(source->else_body, true);
                            typed.cases.push_back(std::move(clause));
                        }
                    }
                }
            }
            typed.id = static_cast<NodeId>(program_.statements.size());
            program_.statements.push_back(std::move(typed));
            result.push_back(static_cast<NodeId>(program_.statements.size() - 1));
        }
        if (new_scope) {
            scopes_.pop_back();
        }
        return result;
    }

    void build_tuple_equality()
    {
        FunctionId next = 0;
        for (const auto &function : program_.functions)
            next = std::max(next, function.id + 1);
        for (auto &instance : program_.instances.entries) {
            if (!instance.tuple_equality)
                continue;
            HIRFunction function;
            function.id = next++;
            instance.methods = { function.id };
            function.name = "__tuple_eq";
            function.file_index = instance.file_index;
            function.generic_parameters = instance.parameters;
            const auto &interface = program_.types.records[program_.types.resolve_alias(
                instance.interface_type)];
            function.return_type = *interface.interface_methods.front().return_type;
            function.declaration = add_declaration(HIRDeclarationKind::Function, function.name,
                function.return_type, std::nullopt, instance.span);
            const auto append = [&](HIRExpression expression) {
                expression.id = static_cast<NodeId>(program_.expressions.size());
                expression.span = instance.span;
                program_.expressions.push_back(std::move(expression));
                return static_cast<NodeId>(program_.expressions.size() - 1);
            };
            for (const auto *name : { "left", "right" }) {
                const auto id = add_declaration(HIRDeclarationKind::Parameter, name,
                    instance.target_type, function.declaration, instance.span);
                function.parameters.push_back({ id, name, instance.target_type, instance.span });
            }
            std::optional<NodeId> combined;
            const auto &tuple = program_.types.records[instance.target_type];
            for (std::size_t i = 0; i < tuple.arguments.size(); ++i) {
                const auto type = tuple.arguments[i].type_id();
                HIRExpression compare;
                compare.kind = HIRExpressionKind::Call;
                compare.type = function.return_type;
                HIRInterfaceCall requirement { .dispatch = EqualityCall { } };
                requirement.parameter_types = { type, type };
                requirement.return_type = function.return_type;
                compare.resolved_call
                    = HIRCallTarget { HIRCallTarget::Kind::Interface, requirement, 0, { } };
                for (const auto &parameter : function.parameters) {
                    HIRExpression read;
                    read.kind = HIRExpressionKind::Read;
                    read.type = instance.target_type;
                    read.category = HIRValueCategory::Location;
                    read.declaration = parameter.declaration;
                    HIRExpression projection;
                    projection.kind = HIRExpressionKind::Index;
                    projection.type = type;
                    projection.category = HIRValueCategory::Location;
                    projection.operand = append(std::move(read));
                    projection.tuple_index = i;
                    compare.arguments.push_back({ append(std::move(projection)), type });
                }
                auto comparison = append(std::move(compare));
                if (combined) {
                    HIRExpression conjunction;
                    conjunction.kind = HIRExpressionKind::Binary;
                    conjunction.type = function.return_type;
                    conjunction.scalar_operator = ScalarOperator::LogicalAnd;
                    conjunction.left = *combined;
                    conjunction.right = comparison;
                    comparison = append(std::move(conjunction));
                }
                combined = comparison;
            }
            HIRStatement statement;
            statement.id = static_cast<NodeId>(program_.statements.size());
            statement.kind = HIRStatementKind::Return;
            statement.expression = combined;
            function.body.push_back(statement.id);
            program_.statements.push_back(std::move(statement));
            program_.functions.push_back(std::move(function));
        }
    }

    NodeId append_conversion(NodeId original, TypeId target, SourceSpan span)
    {
        HIRExpression converted;
        converted.id = static_cast<NodeId>(program_.expressions.size());
        converted.span = span;
        converted.span.file_index = current_file_;
        converted.type = register_type(target);
        const auto converted_type = program_.types.resolve_alias(converted.type);
        const auto original_type
            = program_.types.resolve_alias(program_.expressions[original].type);
        converted.kind = program_.types.records[converted_type].kind == HIRType::Kind::Slice
                && program_.types.records[original_type].kind == HIRType::Kind::Pointer
            ? HIRExpressionKind::ArrayToSlice
            : HIRExpressionKind::Convert;
        converted.operand = original;
        program_.expressions.push_back(std::move(converted));
        return static_cast<NodeId>(program_.expressions.size() - 1);
    }

    NodeId append_address(NodeId value, TypeId type, SourceSpan span)
    {
        HIRExpression address;
        address.id = static_cast<NodeId>(program_.expressions.size());
        address.span = span;
        address.span.file_index = current_file_;
        address.kind = HIRExpressionKind::AddressOf;
        address.type = register_type(type);
        address.operand = value;
        program_.expressions.push_back(std::move(address));
        return static_cast<NodeId>(program_.expressions.size() - 1);
    }

    NodeId append_tuple_projection(NodeId tuple, TypeId element_type, std::size_t index,
        SourceSpan span, bool call_argument_expansion = false)
    {
        HIRExpression projection;
        projection.id = static_cast<NodeId>(program_.expressions.size());
        projection.span = span;
        projection.span.file_index = current_file_;
        projection.kind = HIRExpressionKind::Index;
        projection.type = register_type(element_type);
        projection.category = HIRValueCategory::Location;
        projection.operand = tuple;
        projection.tuple_index = index;
        projection.call_argument_expansion = call_argument_expansion;
        program_.expressions.push_back(std::move(projection));
        return static_cast<NodeId>(program_.expressions.size() - 1);
    }

    bool append_checked_call_arguments(const Expr &source, HIRExpression &call,
        const std::vector<std::optional<NodeId>> &evaluated_children, std::size_t preserved)
    {
        const auto found = facts_->call_arguments.find(&source);
        if (found == facts_->call_arguments.end())
            return false;
        call.arguments.resize(std::min(preserved, call.arguments.size()));
        for (const auto &argument : found->second) {
            const auto source_argument = std::ranges::find_if(source.children,
                [&](const auto &child) { return child.get() == argument.expression; });
            assert(source_argument != source.children.end());
            const auto source_index
                = static_cast<std::size_t>(source_argument - source.children.begin());
            NodeId value;
            if (argument.pack_parameter)
                value = read_pack_element(
                    *argument.pack_parameter, *argument.tuple_index, argument.expression->span);
            else {
                assert(
                    source_index < evaluated_children.size() && evaluated_children[source_index]);
                value = *evaluated_children[source_index];
                if (argument.tuple_index)
                    value = append_tuple_projection(value, argument.type, *argument.tuple_index,
                        argument.expression->span, true);
            }
            auto argument_type = register_type(argument.type);
            if (argument.conversion) {
                value = append_conversion(value, *argument.conversion, argument.expression->span);
                argument_type = register_type(*argument.conversion);
            }
            call.arguments.push_back({ value, argument_type });
        }
        return true;
    }

    void apply_function_instance(const Expr &source, HIRExpression &typed) const
    {
        if (const auto instance = facts_->function_instances.find(&source);
            instance != facts_->function_instances.end() && typed.resolved_call) {
            typed.resolved_call->function = static_cast<FunctionId>(
                symbols_.functions.size() + dispatches_.size() + instance->second.instance);
            typed.resolved_call->arguments = instance->second.arguments;
        }
    }

    NodeId build_expression(const Expr &source, std::optional<TypeId> expected_type = std::nullopt,
        bool preserve_location = false)
    {
        const auto resolved_it = facts_->resolved_expressions.find(&source);
        const ResolvedExpression empty_resolution;
        const auto &resolution = resolved_it == facts_->resolved_expressions.end()
            ? empty_resolution
            : resolved_it->second;
        if (resolution.applied_reference)
            return build_expression(
                *resolution.applied_reference, expected_type, preserve_location);
        HIRExpression typed;
        HIRType unit;
        unit.kind = HIRType::Kind::Tuple;
        typed.type = program_.types.intern(unit);
        program_.types.records[typed.type].span = source.span;
        typed.id = static_cast<NodeId>(program_.expressions.size());
        typed.span = source.span;
        typed.span.file_index = current_file_;
        typed.kind = source.kind == Expr::Kind::Integer ? HIRExpressionKind::Integer
            : source.kind == Expr::Kind::String         ? HIRExpressionKind::Bytes
            : source.kind == Expr::Kind::Boolean        ? HIRExpressionKind::Boolean
            : source.kind == Expr::Kind::Null           ? HIRExpressionKind::Null
            : source.kind == Expr::Kind::Name           ? HIRExpressionKind::Read
            : source.kind == Expr::Kind::Selector       ? HIRExpressionKind::Read
            : source.kind == Expr::Kind::StructLiteral  ? HIRExpressionKind::ConstructStruct
            : source.kind == Expr::Kind::TupleLiteral   ? HIRExpressionKind::ConstructTuple
            : source.kind == Expr::Kind::ArrayLiteral   ? HIRExpressionKind::ConstructArray
            : source.kind == Expr::Kind::Unary
                && source.syntax_operator == SyntaxOperator::AddressOf
            ? HIRExpressionKind::AddressOf
            : source.kind == Expr::Kind::Unary
                && source.syntax_operator == SyntaxOperator::Dereference
            ? HIRExpressionKind::Dereference
            : source.kind == Expr::Kind::Unary   ? HIRExpressionKind::Unary
            : source.kind == Expr::Kind::Slice   ? HIRExpressionKind::SliceRange
            : source.kind == Expr::Kind::Bracket ? HIRExpressionKind::Index
            : source.kind == Expr::Kind::Binary  ? HIRExpressionKind::Binary
            : source.kind == Expr::Kind::Handle  ? HIRExpressionKind::Handle
            : source.kind == Expr::Kind::Catch   ? HIRExpressionKind::Catch
            : source.kind == Expr::Kind::Block   ? HIRExpressionKind::Block
            : source.kind == Expr::Kind::Resume  ? HIRExpressionKind::Resume
                                                 : HIRExpressionKind::Call;
        if (resolution.type != nullptr) {
            const auto found = type_declarations_.find(resolution.type);
            if (found != type_declarations_.end())
                typed.declaration = found->second;
        }
        if (source.kind != Expr::Kind::Integer && source.kind != Expr::Kind::Null) {
            typed.literal = source.value;
            typed.operation = source.value;
        }
        typed.integer_value = source.integer_value;

        if (const auto found = facts_->expression_types.find(&source);
            found != facts_->expression_types.end()) {
            typed.type = register_type(found->second);
        } else if (expected_type.has_value()) {
            typed.type = *expected_type;
        }
        if (const auto found = facts_->expression_categories.find(&source);
            found != facts_->expression_categories.end()) {
            typed.category = found->second;
        }
        if (source.kind == Expr::Kind::FunctionLiteral) {
            const auto &checked = facts_->closures.at(&source);
            auto saved_scopes = scopes_;
            auto saved_parent = current_function_declaration_;
            HIRFunction function;
            function.id = next_closure_++;
            function.closure = true;
            function.generic_parameters = checked.parameters;
            function.name = std::format("$closure{}", function.id);
            function.file_index = current_file_;
            function.span = typed.span;
            const auto signature = program_.types.records[program_.types.resolve_alias(typed.type)];
            function.return_type = signature.arguments.front().type_id();
            function.effect_bounds = signature.function_effects;
            function.declaration = add_declaration(HIRDeclarationKind::Function, function.name,
                function.return_type, std::nullopt, typed.span);
            current_function_declaration_ = function.declaration;
            scopes_.clear();
            scopes_.emplace_back();
            for (const auto &name : checked.captures) {
                std::optional<DeclarationId> outer;
                for (const auto &scope : std::views::reverse(saved_scopes))
                    if (auto it = scope.find(name); it != scope.end()) {
                        outer = it->second;
                        break;
                    }
                typed.captures.push_back(*outer);
                const auto original = program_.declarations[*outer];
                auto id = add_declaration(HIRDeclarationKind::Parameter, name, original.type,
                    function.declaration, typed.span, original.read_only);
                function.captures.push_back({ id, name, original.type, typed.span });
                scopes_.back().emplace(name, id);
            }
            for (size_t i = 0; i < source.function_parameters.size(); ++i) {
                const auto &p = source.function_parameters[i];
                auto type = signature.arguments[i + 1].type_id();
                auto id = add_declaration(
                    HIRDeclarationKind::Parameter, p.name, type, function.declaration, p.span);
                function.parameters.push_back({ id, p.name, type, p.span });
                scopes_.back().emplace(p.name, id);
            }
            if (source.function_expression_body) {
                auto body
                    = build_expression(*source.function_expression_body, function.return_type);
                append_completion(function.body, body, typed.span);
            } else
                function.body = build_statements(source.body, false);
            scopes_ = std::move(saved_scopes);
            current_function_declaration_ = saved_parent;
            typed.kind = HIRExpressionKind::FunctionAddress;
            typed.resolved_call = HIRCallTarget { };
            typed.resolved_call->function = function.id;
            for (const auto &parameter : checked.parameters) {
                if (parameter.kind == GenericParameter::Kind::Type) {
                    HIRType type;
                    type.parameter = parameter.symbol;
                    typed.resolved_call->arguments.emplace_back(program_.types.intern(type));
                } else
                    typed.resolved_call->arguments.emplace_back(
                        ConstantExpression::parameter_value(parameter.symbol));
            }
            program_.functions.push_back(std::move(function));
            typed.id = static_cast<NodeId>(program_.expressions.size());
            program_.expressions.push_back(std::move(typed));
            return static_cast<NodeId>(program_.expressions.size() - 1);
        }
        if (source.kind == Expr::Kind::Name && resolution.intrinsic == HIRIntrinsic::Print) {
            const auto function_type = program_.types.resolve_alias(typed.type);
            if (function_type < program_.types.records.size()
                && program_.types.records[function_type].kind == HIRType::Kind::Function
                && program_.types.records[function_type].arguments.size() == 2) {
                typed.kind = HIRExpressionKind::FunctionAddress;
                typed.resolved_call = HIRCallTarget { };
                typed.resolved_call->function = print_function(typed.type, source.span);
                typed.id = static_cast<NodeId>(program_.expressions.size());
                program_.expressions.push_back(std::move(typed));
                return static_cast<NodeId>(program_.expressions.size() - 1);
            }
        }
        if (resolution.global) {
            typed.kind = HIRExpressionKind::Read;
            typed.declaration = global_declarations_.at(resolution.global);
            const auto conversion = facts_->implicit_conversions.find(&source);
            if (conversion != facts_->implicit_conversions.end())
                typed.type = facts_->implicit_conversion_sources.at(&source);
            typed.id = static_cast<NodeId>(program_.expressions.size());
            program_.expressions.push_back(std::move(typed));
            const auto result = static_cast<NodeId>(program_.expressions.size() - 1);
            return conversion == facts_->implicit_conversions.end()
                ? result
                : append_conversion(result, conversion->second, source.span);
        }
        if (resolution.constant_binding) {
            if (!preserve_location) {
                if (const auto value
                    = facts_->constant_binding_values.find(resolution.constant_binding);
                    value != facts_->constant_binding_values.end())
                    return build_constant_expression(value->second, typed.type, source.span);
            }
            std::optional<DeclarationId> declaration;
            if (const auto found = global_declarations_.find(resolution.constant_binding);
                found != global_declarations_.end())
                declaration = found->second;
            else
                declaration = resolve_name(resolution.constant_binding->name);
            if (declaration) {
                typed.kind = HIRExpressionKind::Read;
                typed.declaration = *declaration;
                typed.category = HIRValueCategory::Location;
                const auto conversion = facts_->implicit_conversions.find(&source);
                if (conversion != facts_->implicit_conversions.end())
                    typed.type = facts_->implicit_conversion_sources.at(&source);
                typed.id = static_cast<NodeId>(program_.expressions.size());
                program_.expressions.push_back(std::move(typed));
                const auto result = static_cast<NodeId>(program_.expressions.size() - 1);
                return conversion == facts_->implicit_conversions.end()
                    ? result
                    : append_conversion(result, conversion->second, source.span);
            }
        }
        if (resolution.property_projection.has_value()) {
            typed.kind = HIRExpressionKind::PropertyProjection;
            typed.property_projection = resolution.property_projection;
            typed.constant = resolution.constant;
            if (!source.children.empty()) {
                auto base = build_expression(*source.children.front());
                for (std::size_t index = 0; index < resolution.property_base_dereferences;
                    ++index) {
                    const auto pointer_type
                        = program_.types.resolve_alias(program_.expressions[base].type);
                    if (pointer_type >= program_.types.records.size())
                        break;
                    const auto &pointer = program_.types.records[pointer_type];
                    if (pointer.kind != HIRType::Kind::Pointer || pointer.arguments.size() != 1)
                        break;
                    HIRExpression dereference;
                    dereference.id = static_cast<NodeId>(program_.expressions.size());
                    dereference.span = program_.expressions[base].span;
                    dereference.kind = HIRExpressionKind::Dereference;
                    dereference.type = pointer.arguments.front().type_id();
                    dereference.category = HIRValueCategory::Location;
                    dereference.operand = base;
                    program_.expressions.push_back(std::move(dereference));
                    base = static_cast<NodeId>(program_.expressions.size() - 1);
                }
                typed.operand = base;
            }
            const auto conversion = facts_->implicit_conversions.find(&source);
            if (conversion != facts_->implicit_conversions.end()) {
                if (const auto original = facts_->implicit_conversion_sources.find(&source);
                    original != facts_->implicit_conversion_sources.end())
                    typed.type = register_type(original->second);
            }
            typed.id = static_cast<NodeId>(program_.expressions.size());
            const auto projection_id = typed.id;
            program_.expressions.push_back(std::move(typed));
            if (conversion != facts_->implicit_conversions.end())
                return append_conversion(projection_id, conversion->second, source.span);
            return projection_id;
        }
        if (resolution.constant) {
            if (resolution.constant->kind == ConstantExpression::Kind::Aggregate) {
                const auto &constant = *resolution.constant;
                const auto aggregate_type = register_type(constant.aggregate_type);
                const auto &record
                    = program_.types.records[program_.types.resolve_alias(aggregate_type)];
                HIRExpression aggregate;
                aggregate.id = static_cast<NodeId>(program_.expressions.size());
                aggregate.span = source.span;
                aggregate.span.file_index = current_file_;
                aggregate.type = aggregate_type;
                aggregate.category = HIRValueCategory::Value;
                if (record.kind == HIRType::Kind::Tuple) {
                    aggregate.kind = HIRExpressionKind::ConstructTuple;
                    for (std::size_t i = 0; i < constant.elements.size(); ++i) {
                        const auto type = record.arguments[i].type_id();
                        aggregate.arguments.push_back(
                            { build_constant_expression(*constant.elements[i], type, source.span),
                                type });
                    }
                } else if (record.kind == HIRType::Kind::Array) {
                    aggregate.kind = HIRExpressionKind::ConstructArray;
                    for (const auto &element : constant.elements) {
                        const auto child = build_constant_expression(
                            *element, record.arguments.front().type_id(), source.span);
                        aggregate.arguments.push_back({ child, program_.expressions[child].type });
                    }
                } else if (record.declaration_kind == TypeDecl::Kind::Enum) {
                    aggregate.kind = HIRExpressionKind::ConstructEnum;
                    const auto variant = std::find_if(
                        record.variants.begin(), record.variants.end(), [&](const auto &candidate) {
                            return candidate.name == constant.variant_name;
                        });
                    if (variant != record.variants.end()) {
                        aggregate.variant = variant->declaration;
                        if (!constant.elements.empty())
                            aggregate.operand
                                = build_constant_expression(*constant.elements.front(),
                                    variant->payload.value_or(0), source.span);
                    }
                } else {
                    aggregate.kind = HIRExpressionKind::ConstructStruct;
                    for (std::size_t index = 0; index < constant.elements.size(); ++index) {
                        if (index >= constant.member_names.size())
                            continue;
                        const auto field = std::find_if(
                            record.fields.begin(), record.fields.end(), [&](const auto &candidate) {
                                return candidate.name == constant.member_names[index];
                            });
                        if (field == record.fields.end())
                            continue;
                        const auto child = build_constant_expression(
                            *constant.elements[index], field->type, source.span);
                        aggregate.field_values.emplace_back(field->declaration, child);
                    }
                }
                program_.expressions.push_back(std::move(aggregate));
                return static_cast<NodeId>(program_.expressions.size() - 1);
            }
            const auto conversion = facts_->implicit_conversions.find(&source);
            if (conversion != facts_->implicit_conversions.end()) {
                if (const auto original = facts_->implicit_conversion_sources.find(&source);
                    original != facts_->implicit_conversion_sources.end())
                    typed.type = register_type(original->second);
            }
            typed.kind = HIRExpressionKind::Constant;
            typed.constant = resolution.constant;
            typed.integer_value.reset();
            typed.operation.clear();
            if (resolution.evaluate_constant_base)
                typed.operand = build_expression(*source.children.front());
            if (const auto value = TypeAnalysis(program_.types).inspect(typed.type).dependent
                    ? std::nullopt
                    : evaluate(*typed.constant)) {
                if (const auto *integer = std::get_if<BigInt>(&*value)) {
                    if (const auto bits = program_.types.float_type(typed.type)) {
                        typed.kind = HIRExpressionKind::Constant;
                        typed.floating_value = BigFloat(*integer).rounded(*bits).words();
                        typed.integer_value.reset();
                    } else {
                        typed.kind = HIRExpressionKind::Integer;
                        typed.integer_value = *integer;
                    }
                } else if (const auto *boolean = std::get_if<bool>(&*value)) {
                    typed.kind = HIRExpressionKind::Boolean;
                    typed.literal = typed.operation = *boolean ? "true" : "false";
                } else if (const auto *bytes = std::get_if<std::string>(&*value)) {
                    typed.kind = HIRExpressionKind::Bytes;
                    typed.literal = typed.operation = *bytes;
                } else {
                    typed.kind = HIRExpressionKind::Constant;
                    typed.floating_value
                        = std::get<BigFloat>(*value)
                              .rounded(program_.types.float_type(typed.type).value_or(64))
                              .words();
                }
                typed.constant.reset();
            }
            typed.id = static_cast<NodeId>(program_.expressions.size());
            program_.expressions.push_back(std::move(typed));
            const auto result = static_cast<NodeId>(program_.expressions.size() - 1);
            return conversion != facts_->implicit_conversions.end()
                ? append_conversion(result, conversion->second, source.span)
                : result;
        }
        if (typed.kind == HIRExpressionKind::Unary || typed.kind == HIRExpressionKind::Binary)
            typed.scalar_operator = facts_->scalar_operators.at(&source);
        std::vector<std::optional<NodeId>> evaluated_children(source.children.size());
        if (const auto effect = facts_->effect_calls.find(&source);
            effect != facts_->effect_calls.end()) {
            typed.kind = HIRExpressionKind::Perform;
            typed.effect_type = register_type(effect->second.effect_type);
            typed.effect_operation = effect->second.operation;
            typed.effect_operation_arguments = effect->second.arguments;
            for (std::size_t index = 1; index < source.children.size(); ++index)
                if (!facts_->pack_references.contains(source.children[index].get()))
                    evaluated_children[index] = build_expression(*source.children[index]);
            if (!append_checked_call_arguments(source, typed, evaluated_children, 0))
                for (std::size_t index = 1; index < source.children.size(); ++index) {
                    const auto argument = *evaluated_children[index];
                    typed.arguments.push_back({ argument, program_.expressions[argument].type });
                }
            typed.id = static_cast<NodeId>(program_.expressions.size());
            program_.expressions.push_back(std::move(typed));
            return static_cast<NodeId>(program_.expressions.size() - 1);
        }
        if (source.kind == Expr::Kind::Handle) {
            const auto checked = facts_->handler_selections.find(&source);
            if (source.handler) {
                auto entry = build_expression(*source.handler);
                if (checked != facts_->handler_selections.end()
                    && checked->second->addressed_entry) {
                    const auto pointer = program_.types.pointer_type(
                        program_.expressions[entry].type, checked->second->read_only_entry);
                    entry = append_address(entry, pointer, source.handler->span);
                }
                typed.handler_entry = entry;
            }
            if (const auto selected = facts_->handler_selections.find(&source);
                selected != facts_->handler_selections.end()) {
                for (const auto &selection : selected->second->bindings) {
                    HandlerBinding binding;
                    binding.effect_type = register_type(selection.effect);
                    for (const auto &operation : selection.operations) {
                        HandlerBinding::Operation lowered;
                        lowered.name = operation.name;
                        lowered.receiver_type = register_type(operation.receiver_type);
                        lowered.dereference_receiver
                            = selected->second->addressed_entry && !operation.address_receiver;
                        lowered.function = static_cast<FunctionId>(
                            symbols_.functions.size() + operation.dispatch);
                        const auto &dispatch = dispatches_[operation.dispatch];
                        lowered.operation_parameter_count = dispatch.operation_parameter_count;
                        for (const auto &argument : dispatch.operation_arguments) {
                            if (argument.is_pack())
                                lowered.operation_arguments.insert(
                                    lowered.operation_arguments.end(), argument.pack().begin(),
                                    argument.pack().end());
                            else
                                lowered.operation_arguments.push_back(argument);
                        }
                        for (std::size_t p = 0; p < dispatch.generic_parameters.size()
                                - dispatch.operation_parameter_count;
                            ++p) {
                            const auto &parameter = dispatch.generic_parameters[p];
                            if (parameter.kind == GenericParameter::Kind::Type) {
                                HIRType type;
                                type.parameter = parameter.symbol;
                                lowered.arguments.emplace_back(program_.types.intern(type));
                            } else {
                                auto value = ConstantExpression::parameter_value(parameter.symbol);
                                if (parameter.kind == GenericParameter::Kind::String)
                                    value.string_type = true;
                                else if (parameter.constant_type)
                                    value.integer_type
                                        = program_.types.integer_type(*parameter.constant_type);
                                lowered.arguments.emplace_back(std::move(value));
                            }
                        }
                        binding.operations.push_back(std::move(lowered));
                    }
                    typed.handler_bindings.push_back(std::move(binding));
                }
            }
            if (!source.children.empty())
                typed.operand = build_expression(*source.children.front());
            else
                typed.body = build_statements(source.body, true);
            typed.id = static_cast<NodeId>(program_.expressions.size());
            program_.expressions.push_back(std::move(typed));
            return static_cast<NodeId>(program_.expressions.size() - 1);
        }
        if (source.kind == Expr::Kind::Block) {
            typed.body = build_statements(source.body, true);
            typed.id = static_cast<NodeId>(program_.expressions.size());
            program_.expressions.push_back(std::move(typed));
            return static_cast<NodeId>(program_.expressions.size() - 1);
        }
        if (source.kind == Expr::Kind::Catch) {
            const auto &checked = facts_->catch_scopes.at(&source);
            if (checked->bindings.empty())
                return build_expression(*source.children.front(), expected_type);
            for (const auto &binding : checked->bindings) {
                const auto &dispatch = catch_dispatches_.at(binding.dispatch);
                const auto &clause = *dispatch.clause;
                HIRCatchClause lowered;
                lowered.pattern.effect_type = register_type(binding.effect_type);
                lowered.pattern.operation = binding.operation;
                lowered.pattern.coverage = binding.coverage;
                if (!clause.wildcard)
                    lowered.pattern.arguments = binding.operation_arguments;
                scopes_.emplace_back();
                if (!clause.wildcard)
                    for (std::size_t index = 0; index < dispatch.parameter_types.size(); ++index) {
                        const auto &name = dispatch.parameter_names[index];
                        const auto type = register_type(dispatch.parameter_types[index]);
                        const auto declaration = add_declaration(HIRDeclarationKind::Local, name,
                            type, current_function_declaration_, clause.span);
                        lowered.parameters.push_back({ declaration, name, type, clause.span });
                        if (!name.empty())
                            scopes_.back().emplace(name, declaration);
                    }
                if (clause.value) {
                    lowered.body = build_expression(*clause.value, typed.type);
                } else {
                    HIRExpression block;
                    block.kind = HIRExpressionKind::Block;
                    block.type = register_type(facts_->block_types.at(&*clause.body));
                    block.category = program_.types.records[block.type].kind == HIRType::Kind::Never
                        ? HIRValueCategory::Never
                        : HIRValueCategory::Value;
                    block.span = clause.span;
                    block.body = build_statements(*clause.body, true);
                    block.id = static_cast<NodeId>(program_.expressions.size());
                    lowered.body = block.id;
                    program_.expressions.push_back(std::move(block));
                }
                scopes_.pop_back();
                typed.catch_clauses.push_back(std::move(lowered));
            }
            typed.operand = build_expression(*source.children.front());
            typed.id = static_cast<NodeId>(program_.expressions.size());
            program_.expressions.push_back(std::move(typed));
            return static_cast<NodeId>(program_.expressions.size() - 1);
        }
        if (source.kind == Expr::Kind::Resume) {
            if (!source.children.empty())
                typed.operand = build_expression(*source.children.front());
            typed.id = static_cast<NodeId>(program_.expressions.size());
            program_.expressions.push_back(std::move(typed));
            return static_cast<NodeId>(program_.expressions.size() - 1);
        }
        std::vector<NodeId> children;
        std::optional<DeclarationId> variant_declaration;
        if (source.kind == Expr::Kind::Selector && !source.children.empty()
            && source.children.front()->kind == Expr::Kind::Name) {
            const auto qualifier = resolve_name(source.children.front()->value);
            const auto *declaration
                = qualifier.has_value() ? find_declaration(*qualifier) : nullptr;
            if (declaration != nullptr && declaration->kind == HIRDeclarationKind::Type) {
                const auto selected = resolve_selector(declaration->type, source.value);
                const auto *member = selected.has_value() ? find_declaration(*selected) : nullptr;
                if (member != nullptr && member->kind == HIRDeclarationKind::Variant) {
                    variant_declaration = member->id;
                }
            }
        }
        for (std::size_t index = 0; index < source.children.size(); ++index) {
            if (facts_->pack_references.contains(source.children[index].get()))
                continue;
            if (source.kind == Expr::Kind::Call && index == 0
                && (!resolution.fields.empty()
                    || source.children[index]->kind == Expr::Kind::TypeConstructor))
                continue;
            if (source.kind == Expr::Kind::Call && index > 0 && !source.children.empty()) {
                const auto &query = source.children.front()->reference();
                if (query.kind == Expr::Kind::Name
                    && (query.value == "sizeof" || query.value == "alignof"))
                    continue;
            }
            if ((source.kind == Expr::Kind::Selector
                    && (resolution.function != nullptr || resolution.interface_call
                        || resolution.variant != nullptr)))
                break;
            if (variant_declaration.has_value())
                break;
            NodeId child;
            if (source.kind == Expr::Kind::Call && index == 0
                && source.children[index]->kind == Expr::Kind::Selector) {
                child = build_expression(*source.children[index], typed.type);
            } else {
                const bool child_location = index == 0
                    && ((source.kind == Expr::Kind::Unary
                            && source.syntax_operator == SyntaxOperator::AddressOf)
                        || (preserve_location
                            && (source.kind == Expr::Kind::Selector
                                || source.kind == Expr::Kind::Bracket)));
                child = build_expression(*source.children[index], std::nullopt, child_location);
            }
            children.push_back(child);
            evaluated_children[index] = child;
        }
        if (source.kind == Expr::Kind::Name) {
            if (resolution.variant != nullptr) {
                const auto found = variant_declarations_.find(resolution.variant);
                if (found != variant_declarations_.end()) {
                    typed.declaration = found->second;
                    typed.variant = found->second;
                    typed.kind = HIRExpressionKind::ConstructEnum;
                }
            } else if (resolution.function != nullptr) {
                const auto found = function_declarations_.find(resolution.function);
                if (found != function_declarations_.end())
                    typed.declaration = found->second;
            }
            if (!typed.declaration.has_value())
                typed.declaration = resolve_name(source.value);
            if (typed.declaration.has_value()) {
                const auto *declaration = find_declaration(*typed.declaration);
                if (declaration != nullptr && declaration->kind == HIRDeclarationKind::Value)
                    typed.kind = HIRExpressionKind::ConstructStruct;
            }
        } else if (source.kind == Expr::Kind::Selector) {
            if (resolution.function != nullptr) {
                const auto found = function_declarations_.find(resolution.function);
                if (found != function_declarations_.end())
                    typed.declaration = found->second;
            } else if (resolution.variant != nullptr) {
                const auto found = variant_declarations_.find(resolution.variant);
                if (found != variant_declarations_.end())
                    typed.declaration = found->second;
                typed.kind = HIRExpressionKind::ConstructEnum;
                typed.variant = typed.declaration;
            } else if (variant_declaration.has_value()) {
                typed.declaration = variant_declaration;
                typed.kind = HIRExpressionKind::ConstructEnum;
                typed.variant = typed.declaration;
            } else if (!children.empty()) {
                auto base = children.front();
                while (true) {
                    const auto pointee = dereferenced_type(program_.expressions[base].type);
                    if (!pointee.has_value())
                        break;
                    HIRExpression dereference;
                    dereference.id = static_cast<NodeId>(program_.expressions.size());
                    dereference.span = typed.span;
                    dereference.kind = HIRExpressionKind::Dereference;
                    dereference.type = *pointee;
                    dereference.category = HIRValueCategory::Location;
                    dereference.operand = base;
                    program_.expressions.push_back(std::move(dereference));
                    base = static_cast<NodeId>(program_.expressions.size() - 1);
                }
                typed.operand = base;
                typed.declaration = resolve_selector(program_.expressions[base].type, source.value);
            }
        } else if (source.kind == Expr::Kind::Unary && !children.empty()) {
            typed.operand = children.front();
        } else if (source.kind == Expr::Kind::Binary && children.size() == 2) {
            if (resolution.function || resolution.interface_call) {
                const bool negate = typed.scalar_operator == ScalarOperator::NotEqual;
                typed.kind = HIRExpressionKind::Call;
                typed.scalar_operator = ScalarOperator::None;
                HIRCallTarget target;
                target.kind = resolution.interface_call ? HIRCallTarget::Kind::Interface
                                                        : HIRCallTarget::Kind::Function;
                target.interface_call = resolution.interface_call;
                if (resolution.function)
                    target.function = function_ids_.at(resolution.function);
                if (const auto arguments = facts_->expression_generic_arguments.find(&source);
                    arguments != facts_->expression_generic_arguments.end())
                    target.arguments = arguments->second;
                typed.resolved_call = std::move(target);
                apply_function_instance(source, typed);
                for (const auto child : children)
                    typed.arguments.push_back({ child, program_.expressions[child].type });
                if (negate) {
                    typed.id = static_cast<NodeId>(program_.expressions.size());
                    program_.expressions.push_back(typed);
                    typed.kind = HIRExpressionKind::Unary;
                    typed.scalar_operator = ScalarOperator::LogicalNot;
                    typed.operand = typed.id;
                    typed.resolved_call.reset();
                    typed.arguments.clear();
                }
            } else {
                typed.left = children[0];
                typed.right = children[1];
            }
        } else if (source.kind == Expr::Kind::Slice) {
            if (const auto original = facts_->implicit_conversion_sources.find(&source);
                original != facts_->implicit_conversion_sources.end())
                typed.type = register_type(original->second);
            auto base = children.front();
            const auto source_type = program_.expressions[base].type;
            const auto source_kind
                = program_.types.records[program_.types.resolve_alias(source_type)].kind;
            if (source_kind == HIRType::Kind::Array && typed.category != HIRValueCategory::Never) {
                const auto pointer = program_.types.pointer_type(source_type,
                    program_.types.records[program_.types.resolve_alias(typed.type)].read_only);
                base = append_address(base, pointer, typed.span);
            }
            if ((source_kind == HIRType::Kind::Array || source_kind == HIRType::Kind::Pointer)
                && typed.category != HIRValueCategory::Never)
                base = append_conversion(base, typed.type, source.span);
            typed.operand = base;
            typed.left = children[1];
            if (children.size() == 3)
                typed.right = children[2];
        } else if (source.kind == Expr::Kind::Bracket) {
            typed.operand = children.front();
            if (resolution.positional_field) {
                typed.kind = HIRExpressionKind::Read;
                typed.declaration = field_declarations_.at(resolution.positional_field);
            } else if (resolution.tuple_index) {
                typed.tuple_index = resolution.tuple_index;
            } else {
                typed.index = build_expression(*source.generic_arguments.front().expression);
            }
        }
        if (source.kind == Expr::Kind::Call && !resolution.fields.empty()) {
            typed.kind = HIRExpressionKind::ConstructStruct;
        } else if (source.kind == Expr::Kind::Call && !source.children.empty()
            && source.children.front()->kind == Expr::Kind::TypeConstructor) {
            if (children.size() == 1) {
                typed.kind = HIRExpressionKind::Convert;
                typed.operand = children.front();
            } else if (children.size() == 2) {
                typed.kind = HIRExpressionKind::SliceConstruct;
                typed.left = children[0];
                typed.right = children[1];
            }
        } else if (source.kind == Expr::Kind::Call && !source.children.empty()) {
            const auto &callee = source.children.front()->reference();
            const auto callee_it = facts_->resolved_expressions.find(&callee);
            const ResolvedExpression empty_callee;
            const auto &callee_resolution = callee_it == facts_->resolved_expressions.end()
                ? empty_callee
                : callee_it->second;
            const auto callee_id = children.front();
            auto target_decl = program_.expressions[callee_id].declaration;
            if (callee_resolution.function != nullptr) {
                const auto found = function_declarations_.find(callee_resolution.function);
                if (found != function_declarations_.end())
                    target_decl = found->second;
            }
            if (callee_resolution.variant != nullptr) {
                const auto found = variant_declarations_.find(callee_resolution.variant);
                if (found != variant_declarations_.end())
                    target_decl = found->second;
            }
            if (callee_resolution.type != nullptr) {
                const auto found = type_declarations_.find(callee_resolution.type);
                if (found != type_declarations_.end())
                    target_decl = found->second;
            }
            const auto target = target_decl.has_value() ? find_declaration(*target_decl) : nullptr;
            if (callee.kind == Expr::Kind::Name
                && (callee.value == "sizeof" || callee.value == "alignof")) {
                typed.kind = callee.value == "sizeof" ? HIRExpressionKind::TypeSize
                                                      : HIRExpressionKind::TypeAlignment;
                const auto &generic_arguments = facts_->expression_generic_arguments.at(&source);
                if (generic_arguments.size() == 1)
                    typed.layout_type = register_type(generic_arguments.front().type_id());
            } else if (callee.kind == Expr::Kind::Name && callee.value == "ptr_cast") {
                typed.kind = HIRExpressionKind::Convert;
                if (children.size() > 1)
                    typed.operand = children[1];
            } else if (callee.kind == Expr::Kind::Name && callee.value == "align_cast") {
                typed.kind = HIRExpressionKind::AlignCast;
                if (children.size() > 1)
                    typed.operand = children[1];
            }
            if (callee_resolution.intrinsic) {
                const auto intrinsic = *callee_resolution.intrinsic;
                typed.intrinsic = intrinsic;
                typed.kind = intrinsic == HIRIntrinsic::Print ? HIRExpressionKind::Print
                                                              : HIRExpressionKind::Panic;
                if (children.size() > 1) {
                    typed.operand = children[1];
                    if (intrinsic == HIRIntrinsic::Print) {
                        const auto operand_type = program_.expressions[children[1]].type;
                        typed.arguments.push_back({ children[1], operand_type });
                    }
                }
            } else if (target != nullptr && target->kind == HIRDeclarationKind::Variant) {
                typed.kind = HIRExpressionKind::ConstructEnum;
                typed.variant = target->id;
                if (children.size() > 1)
                    typed.operand = children[1];
            } else {
                if (callee.kind == Expr::Kind::Selector
                    && callee_resolution.method_base != ResolvedExpression::MethodBase::None
                    && !callee.children.empty()) {
                    auto base = build_expression(*callee.children.front());
                    if (callee_resolution.method_base == ResolvedExpression::MethodBase::Address) {
                        TypeId first_type;
                        if (callee_resolution.interface_call) {
                            first_type = callee_resolution.interface_call->parameter_types.front();
                        } else {
                            const auto &generic_arguments
                                = facts_->expression_generic_arguments.at(&source);
                            const auto &first_source
                                = callee_resolution.function->parameters.front().type;
                            first_type
                                = TypeSubstitution(program_.types,
                                    symbols_.parameters.at(callee_resolution.function),
                                    generic_arguments)
                                      .apply(facts_->checked_type_expressions.at(&first_source));
                        }
                        base = append_address(base, first_type, callee.children.front()->span);
                    }
                    typed.arguments.push_back({ base, program_.expressions[base].type });
                }
                if (target != nullptr && target->kind == HIRDeclarationKind::Type) {
                    typed.kind = HIRExpressionKind::Convert;
                    if (children.size() > 1)
                        typed.operand = children[1];
                }
                if (callee_resolution.interface_call) {
                    HIRCallTarget target;
                    target.kind = HIRCallTarget::Kind::Interface;
                    target.interface_call = callee_resolution.interface_call;
                    typed.resolved_call = std::move(target);
                    const std::size_t inserted
                        = callee_resolution.method_base != ResolvedExpression::MethodBase::None;
                    for (std::size_t i = inserted;
                        i < callee_resolution.interface_call->parameter_types.size()
                        && i - inserted + 1 < children.size();
                        ++i)
                        typed.arguments.push_back({ children[i - inserted + 1],
                            register_type(callee_resolution.interface_call->parameter_types[i]) });
                }
                if (target_decl.has_value()) {
                    const auto found = std::find_if(
                        function_ids_.begin(), function_ids_.end(), [&](const auto &item) {
                            return function_declarations_.at(item.first) == *target_decl;
                        });
                    if (found != function_ids_.end()) {
                        HIRCallTarget target;
                        target.kind = HIRCallTarget::Kind::Function;
                        target.function = found->second;
                        typed.resolved_call = std::move(target);
                        const auto &resolved_arguments
                            = facts_->expression_generic_arguments.at(&source);
                        typed.resolved_call->arguments = resolved_arguments;
                        const auto function = function_sources_.find(found->second);
                        if (function != function_sources_.end()) {
                            const std::size_t inserted = callee_resolution.method_base
                                    != ResolvedExpression::MethodBase::None
                                ? 1
                                : 0;
                            for (std::size_t index = inserted;
                                index < function->second->parameters.size()
                                && index - inserted + 1 < children.size();
                                ++index) {
                                const auto &parameter_source
                                    = function->second->parameters[index].type;
                                const auto checked = signature_facts_.checked_type_expressions.at(
                                    &parameter_source);
                                const auto parameter_type = TypeSubstitution(program_.types,
                                    symbols_.parameters.at(function->second), resolved_arguments)
                                                                .apply(checked);
                                const auto parameter = register_type(parameter_type);
                                typed.arguments.push_back(
                                    { children[index - inserted + 1], parameter });
                            }
                            if (function->second->c_variadic) {
                                for (std::size_t index
                                    = function->second->parameters.size() - inserted + 1;
                                    index < children.size(); ++index) {
                                    const auto child = children[index];
                                    typed.arguments.push_back(
                                        { child, program_.expressions[child].type });
                                }
                            }
                        }
                    }
                }
            }
        }
        std::size_t preserved_arguments = 0;
        if (!source.children.empty()) {
            const auto &callee = source.children.front()->reference();
            if (const auto resolved = facts_->resolved_expressions.find(&callee);
                resolved != facts_->resolved_expressions.end()
                && resolved->second.method_base != ResolvedExpression::MethodBase::None)
                preserved_arguments = 1;
        }
        const bool has_expanded_arguments
            = append_checked_call_arguments(source, typed, evaluated_children, preserved_arguments);
        if (facts_->variadic_calls.contains(&source)) {
            const auto &callee = source.children.front()->reference();
            const auto &callee_resolution = facts_->resolved_expressions.at(&callee);
            const std::size_t inserted
                = callee_resolution.method_base != ResolvedExpression::MethodBase::None;
            if (!has_expanded_arguments) {
                typed.arguments.resize(inserted);
                for (std::size_t index = 1; index < children.size(); ++index)
                    typed.arguments.push_back(
                        { children[index], program_.expressions[children[index]].type });
            }
        }
        if (source.kind == Expr::Kind::Call)
            apply_function_instance(source, typed);
        if (source.kind == Expr::Kind::Call && !source.children.empty()) {
            const auto callee
                = facts_->resolved_expressions.find(&source.children.front()->reference());
            if (callee != facts_->resolved_expressions.end() && callee->second.function) {
                const auto &parameters = callee->second.function->parameters;
                for (std::size_t index = std::min(parameters.size(), typed.arguments.size());
                    index > 0; --index)
                    if (symbols_.constant_parameters.contains(&parameters[index - 1]))
                        typed.arguments.erase(
                            typed.arguments.begin() + static_cast<std::ptrdiff_t>(index - 1));
            }
        }
        if (resolution.function
            && (source.kind == Expr::Kind::Name || source.kind == Expr::Kind::Selector)
            && (program_.types.records[program_.types.resolve_alias(typed.type)].kind
                    == HIRType::Kind::Function
                || (program_.types.records[program_.types.resolve_alias(typed.type)].kind
                        == HIRType::Kind::CFunction
                    && (resolution.function->external_c_abi
                        || resolution.function->export_symbol)))) {
            typed.kind = HIRExpressionKind::FunctionAddress;
            HIRCallTarget target;
            target.function = function_ids_.at(resolution.function);
            typed.resolved_call = target;
        }
        if (resolution.indirect_call) {
            typed.kind = HIRExpressionKind::IndirectCall;
            typed.operand = children.front();
            if (!has_expanded_arguments) {
                typed.arguments.clear();
                const auto &signature = program_.types.records[program_.types.resolve_alias(
                    program_.expressions[children.front()].type)];
                for (std::size_t index = 1; index < children.size(); ++index)
                    typed.arguments.push_back({ children[index],
                        index < signature.arguments.size()
                            ? signature.arguments[index].type_id()
                            : program_.expressions[children[index]].type });
            }
        }
        if (typed.kind == HIRExpressionKind::ConstructTuple) {
            const auto &tuple = program_.types.records[program_.types.resolve_alias(typed.type)];
            for (std::size_t i = 0; i < children.size(); ++i)
                typed.arguments.push_back({ children[i], tuple.arguments[i].type_id() });
        }
        if (typed.kind == HIRExpressionKind::ConstructStruct) {
            for (std::size_t index = 0; index < resolution.fields.size() && index < children.size();
                ++index) {
                if (resolution.fields[index] == nullptr)
                    continue;
                typed.field_values.emplace_back(
                    field_declarations_.at(resolution.fields[index]), children[index]);
            }
        } else if (typed.kind == HIRExpressionKind::ConstructArray
            && typed.type < program_.types.records.size()) {
            const auto &array = program_.types.records[typed.type];
            if (array.kind == HIRType::Kind::Array && array.arguments.size() == 1)
                for (const auto child : children)
                    typed.arguments.push_back({ child, array.arguments.front().type_id() });
        }
        if (const auto conversion = facts_->implicit_conversions.find(&source);
            conversion != facts_->implicit_conversions.end()) {
            if (const auto original = facts_->implicit_conversion_sources.find(&source);
                original != facts_->implicit_conversion_sources.end())
                typed.type = register_type(original->second);
            const auto original_id = static_cast<NodeId>(program_.expressions.size());
            typed.id = original_id;
            program_.expressions.push_back(std::move(typed));
            return append_conversion(original_id, conversion->second, source.span);
        }
        typed.id = static_cast<NodeId>(program_.expressions.size());
        program_.expressions.push_back(std::move(typed));
        const auto source_id = static_cast<NodeId>(program_.expressions.size() - 1);
        return source_id;
    }

    NodeId build_constant_expression(
        const ConstantExpression &constant, TypeId expected, SourceSpan span)
    {
        HIRExpression expression;
        expression.id = static_cast<NodeId>(program_.expressions.size());
        expression.span = span;
        expression.type = register_type(expected);
        if (constant.kind == ConstantExpression::Kind::Aggregate) {
            const auto &record
                = program_.types.records[program_.types.resolve_alias(constant.aggregate_type)];
            expression.type = register_type(constant.aggregate_type);
            if (record.kind == HIRType::Kind::Tuple) {
                expression.kind = HIRExpressionKind::ConstructTuple;
                for (std::size_t i = 0; i < constant.elements.size(); ++i) {
                    const auto type = record.arguments[i].type_id();
                    expression.arguments.push_back(
                        { build_constant_expression(*constant.elements[i], type, span), type });
                }
            } else if (record.kind == HIRType::Kind::Array) {
                expression.kind = HIRExpressionKind::ConstructArray;
                for (const auto &element : constant.elements)
                    expression.arguments.push_back({ build_constant_expression(*element,
                                                         record.arguments.front().type_id(), span),
                        record.arguments.front().type_id() });
            } else if (record.declaration_kind == TypeDecl::Kind::Enum) {
                expression.kind = HIRExpressionKind::ConstructEnum;
                const auto variant = std::find_if(record.variants.begin(), record.variants.end(),
                    [&](const auto &candidate) { return candidate.name == constant.variant_name; });
                if (variant != record.variants.end()) {
                    expression.variant = variant->declaration;
                    if (!constant.elements.empty() && variant->payload)
                        expression.operand = build_constant_expression(
                            *constant.elements.front(), *variant->payload, span);
                }
            } else {
                expression.kind = HIRExpressionKind::ConstructStruct;
                for (std::size_t index = 0; index < constant.elements.size(); ++index) {
                    if (index >= constant.member_names.size())
                        continue;
                    const auto field = std::find_if(
                        record.fields.begin(), record.fields.end(), [&](const auto &candidate) {
                            return candidate.name == constant.member_names[index];
                        });
                    if (field == record.fields.end())
                        continue;
                    expression.field_values.emplace_back(field->declaration,
                        build_constant_expression(*constant.elements[index], field->type, span));
                }
            }
            program_.expressions.push_back(std::move(expression));
            return static_cast<NodeId>(program_.expressions.size() - 1);
        }
        expression.kind = HIRExpressionKind::Constant;
        expression.constant = constant;
        if (const auto value = evaluate(constant)) {
            if (const auto *integer = std::get_if<BigInt>(&*value)) {
                if (const auto bits = program_.types.float_type(expression.type)) {
                    expression.floating_value = BigFloat(*integer).rounded(*bits).words();
                } else {
                    expression.kind = HIRExpressionKind::Integer;
                    expression.integer_value = *integer;
                }
            } else if (const auto *boolean = std::get_if<bool>(&*value)) {
                expression.kind = HIRExpressionKind::Boolean;
                expression.literal = expression.operation = *boolean ? "true" : "false";
            } else if (const auto *bytes = std::get_if<std::string>(&*value)) {
                expression.kind = HIRExpressionKind::Bytes;
                expression.literal = expression.operation = *bytes;
            } else {
                expression.floating_value
                    = std::get<BigFloat>(*value)
                          .rounded(program_.types.float_type(expression.type).value_or(64))
                          .words();
            }
            expression.constant.reset();
        }
        program_.expressions.push_back(std::move(expression));
        return static_cast<NodeId>(program_.expressions.size() - 1);
    }

    [[nodiscard]] std::optional<DeclarationId> resolve_name(const std::string &name) const
    {
        for (const auto &scope : std::views::reverse(scopes_)) {
            const auto found = scope.find(name);
            if (found != scope.end()) {
                return found->second;
            }
        }
        if (const auto found = values_by_name_.find(name); found != values_by_name_.end()) {
            const auto type = types_by_name_.find(name);
            if (type == types_by_name_.end()
                || program_.declarations[type->second].type
                    == program_.declarations[found->second].type)
                return found->second;
        }
        if (const auto found = types_by_name_.find(name); found != types_by_name_.end()) {
            return found->second;
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<DeclarationId> resolve_selector(
        TypeId base_type, const std::string &name) const
    {
        if (base_type >= program_.types.records.size()) {
            return std::nullopt;
        }
        const auto resolved = program_.types.resolve_alias(base_type);
        if (resolved >= program_.types.records.size())
            return std::nullopt;
        const auto &type = program_.types.records[resolved];
        for (const auto &field : type.fields)
            if (field.name == name)
                return field.declaration;
        for (const auto &variant : type.variants)
            if (variant.name == name)
                return variant.declaration;
        return std::nullopt;
    }

    [[nodiscard]] DeclarationId resolve_variant(const HIRType &type, const std::string &name) const
    {
        const auto found = std::find_if(program_.types.records.begin(),
            program_.types.records.end(), [&](const HIRType &candidate) {
                return candidate.kind == HIRType::Kind::Named
                    && (type.symbol != 0 ? candidate.symbol == type.symbol
                                         : candidate.name == type.name);
            });
        if (found != program_.types.records.end()) {
            const auto variant = std::find_if(found->variants.begin(), found->variants.end(),
                [&](const HIRVariant &candidate) { return candidate.name == name; });
            if (variant != found->variants.end()) {
                return variant->declaration;
            }
        }
        return 0;
    }
};

} // namespace

HIRProgram make_hir_program(HIRTypeTable types, const std::vector<SourceFile> &files,
    const CheckedExpressions &facts, const SourceBindings &symbols,
    const std::vector<CheckedEffectDispatch> &dispatches,
    const std::vector<CheckedCatchDispatch> &catch_dispatches,
    const std::vector<CheckedFunctionInstance> &instances,
    const std::unordered_map<const FuncDecl *, ConstraintSet> &constraints, bool test_mode)
{
    return HIRBuilder(std::move(types), files, facts, symbols, dispatches, catch_dispatches,
        instances, constraints, test_mode)
        .build();
}

HIRVerificationResult verify_hir(const HIRProgram &program)
{
    HIRVerificationResult result;
    for (auto &message : program.types.validate())
        result.diagnostics.emplace_back(DiagnosticPhase::HIR, std::move(message));
    if (!result.diagnostics.empty())
        return result;
    const auto fail = [&](std::string message) {
        result.diagnostics.emplace_back(DiagnosticPhase::HIR, std::move(message));
    };
    TypeAnalysis type_analysis(program.types);
    const auto type_exists = [&](TypeId id) {
        return id < program.types.records.size() && !type_analysis.inspect(id).inference;
    };
    const auto declaration_exists = [&](DeclarationId id) {
        return id < program.declarations.size() && program.declarations[id].id == id;
    };
    const auto function_exists = [&](FunctionId id) {
        return std::any_of(program.functions.begin(), program.functions.end(),
            [id](const HIRFunction &item) { return item.id == id; });
    };
    const auto &lifetimes = program.lifetimes;
    const auto lifetime_exists = [&](LifetimeId id) { return id < lifetimes.regions.size(); };
    for (std::size_t id = 0; id < lifetimes.regions.size(); ++id) {
        const auto &region = lifetimes.regions[id];
        if (id == 0 ? region.kind != ObjectLifetime::Kind::Static || region.parent.has_value()
                    : !region.parent || *region.parent >= id
                    || region.kind == ObjectLifetime::Kind::Static)
            fail("HIR object lifetime regions must form a tree rooted at static lifetime");
    }
    for (const auto &[declaration, lifetime] : lifetimes.declarations)
        if (!declaration_exists(declaration) || !lifetime_exists(lifetime))
            fail("HIR declaration has an invalid object lifetime");
    for (const auto *entries : { &lifetimes.expressions, &lifetimes.temporaries })
        for (const auto &[expression, lifetime] : *entries)
            if (expression >= program.expressions.size() || !lifetime_exists(lifetime))
                fail("HIR expression has an invalid object lifetime");
    for (const auto &[expression, declaration] : lifetimes.global_temporaries) {
        const auto owner = lifetimes.temporaries.find(expression);
        if (owner == lifetimes.temporaries.end() || owner->second != 0
            || !declaration_exists(declaration)
            || program.declarations[declaration].kind != HIRDeclarationKind::Global
            || expression >= program.expressions.size()
            || program.declarations[declaration].type != program.expressions[expression].type)
            fail("HIR global-bound temporary has an invalid backing declaration");
    }
    for (const auto &instance : program.instances.entries) {
        if (!type_exists(instance.interface_type) || !type_exists(instance.target_type))
            fail("HIR instance has an invalid interface or target type");
        else if (program.types.records[instance.interface_type].declaration_kind
            != TypeDecl::Kind::Interface)
            fail("HIR instance owner is not an interface");
        for (std::size_t i = 0; i < instance.methods.size(); ++i) {
            if (const auto targets = instance.specialized_methods.find(i);
                targets != instance.specialized_methods.end()) {
                for (const auto &target : targets->second)
                    if (!function_exists(target.function))
                        fail("HIR instance has an invalid specialized implementation");
                continue;
            }
            if (i < instance.variadic_methods.size() && instance.variadic_methods[i]) {
                for (const auto &[arity, method] : *instance.variadic_methods[i])
                    if (!function_exists(method))
                        fail("HIR instance has an invalid variadic implementation");
            } else if (!function_exists(instance.methods[i]))
                fail("HIR instance has an invalid method implementation");
        }
    }
    for (const auto &type : program.types.records) {
        if (type.id >= program.types.records.size())
            fail("HIR type identifier is out of range");
        if (type.kind == HIRType::Kind::Inference)
            fail("HIR contains an unresolved inference variable");
        std::unordered_set<SymbolId> generic_parameters;
        for (const auto &parameter : type.parameters)
            if (!generic_parameters.insert(parameter.symbol).second)
                fail("HIR type has duplicate generic parameters");
        for (const auto &field : type.fields) {
            if (!declaration_exists(field.declaration) || !type_exists(field.type)) {
                fail("HIR field has an invalid declaration or type");
            }
        }
        for (const auto &variant : type.variants) {
            if (!declaration_exists(variant.declaration)
                || (variant.payload.has_value() && !type_exists(*variant.payload))) {
                fail("HIR variant has an invalid declaration or payload type");
            }
        }
    }
    for (std::size_t index = 0; index < program.declarations.size(); ++index) {
        const auto &declaration = program.declarations[index];
        if (declaration.id != index)
            fail("HIR declaration identifiers must be dense and ordered");
        if (!type_exists(declaration.type))
            fail("HIR declaration has an invalid type");
        if (declaration.parent.has_value() && !declaration_exists(*declaration.parent)) {
            fail("HIR declaration has an invalid parent");
        }
    }
    for (const auto &expression : program.expressions) {
        if (expression.kind == HIRExpressionKind::Handle) {
            if (!expression.handler_entry)
                fail("HIR handle has no handler entry");
            else if (*expression.handler_entry >= program.expressions.size())
                fail("HIR handle has an invalid handler entry");
            for (const auto &binding : expression.handler_bindings) {
                if (!type_exists(binding.effect_type) || binding.operations.empty())
                    fail("HIR handle has an invalid effect binding");
                for (const auto &operation : binding.operations)
                    if (!function_exists(operation.function) || operation.entry != 0)
                        fail("HIR handle refers to an invalid handler operation");
            }
            for (const auto statement : expression.body)
                if (statement >= program.statements.size())
                    fail("HIR handle has an invalid body statement");
        }
        if (expression.kind == HIRExpressionKind::Catch) {
            if (!expression.operand || *expression.operand >= program.expressions.size()
                || expression.catch_clauses.empty())
                fail("HIR catch has an invalid protected expression or clauses");
            for (const auto &clause : expression.catch_clauses) {
                if (!type_exists(clause.pattern.effect_type)
                    || program.types
                            .records[program.types.resolve_alias(clause.pattern.effect_type)]
                            .effect_kind
                        != HIRType::EffectKind::Error
                    || clause.pattern.operation.empty()
                    || clause.body >= program.expressions.size())
                    fail("HIR catch has an invalid error pattern or body");
                for (const auto &parameter : clause.parameters)
                    if (!declaration_exists(parameter.declaration) || !type_exists(parameter.type))
                        fail("HIR catch has an invalid pattern parameter");
            }
        }
        for (const auto statement : expression.body)
            if (statement >= program.statements.size())
                fail("HIR block has an invalid body statement");
        if ((expression.kind == HIRExpressionKind::Unary
                && !is_unary_operator(expression.scalar_operator))
            || (expression.kind == HIRExpressionKind::Binary
                && !is_binary_operator(expression.scalar_operator))
            || ((expression.kind != HIRExpressionKind::Unary
                    && expression.kind != HIRExpressionKind::Binary)
                && expression.scalar_operator != ScalarOperator::None))
            fail("HIR expression has an invalid scalar operation");
        if (expression.kind == HIRExpressionKind::Resume && expression.operand.has_value()
            && *expression.operand >= program.expressions.size())
            fail("HIR resume has an invalid argument");
        if (!type_exists(expression.type))
            fail("HIR expression has an invalid type");
        else if (expression.kind == HIRExpressionKind::Null) {
            const auto &type = program.types.records[program.types.resolve_alias(expression.type)];
            if (type.kind != HIRType::Kind::Pointer && type.kind != HIRType::Kind::Slice
                && type.kind != HIRType::Kind::CFunction && !type.parameter)
                fail("HIR nil value requires a pointer or slice type");
        }
        if (expression.property_projection.has_value()
            != (expression.kind == HIRExpressionKind::PropertyProjection))
            fail("HIR property projection metadata does not match its expression kind");
        if (expression.kind == HIRExpressionKind::PropertyProjection) {
            if (!expression.property_projection) {
                fail("HIR property projection is missing its projection kind");
            } else if (!expression.operand || *expression.operand >= program.expressions.size()
                || expression.category != HIRValueCategory::Value) {
                fail("HIR property projection has an invalid operand or value category");
            } else if (type_exists(expression.type)) {
                auto base_type
                    = program.types.resolve_alias(program.expressions[*expression.operand].type);
                if (base_type >= program.types.records.size()) {
                    fail("HIR property projection has an invalid represented type");
                } else {
                    const auto &base = program.types.records[base_type];
                    const auto result_type = program.types.resolve_alias(expression.type);
                    if (result_type >= program.types.records.size()) {
                        fail("HIR property projection has an invalid result type");
                    } else {
                        const auto &result = program.types.records[result_type];
                        const bool usize
                            = result.kind == HIRType::Kind::Named && result.name == "usize";
                        switch (*expression.property_projection) {
                        case HIRPropertyProjection::ArrayLength:
                            if (base.kind != HIRType::Kind::Array || !base.array_length || !usize
                                || !expression.constant)
                                fail("HIR array length projection is invalid");
                            break;
                        case HIRPropertyProjection::SliceLength:
                            if (base.kind != HIRType::Kind::Slice || !usize || expression.constant)
                                fail("HIR slice length projection is invalid");
                            break;
                        case HIRPropertyProjection::SlicePointer:
                            if (base.kind != HIRType::Kind::Slice || base.arguments.size() != 1
                                || result.kind != HIRType::Kind::Pointer
                                || result.arguments.size() != 1
                                || result.read_only != base.read_only
                                || !program.types.equivalent(result.arguments.front().type_id(),
                                    base.arguments.front().type_id())
                                || expression.constant)
                                fail("HIR slice pointer projection is invalid ("
                                    + program.types.display(base_type) + " -> "
                                    + program.types.display(expression.type) + ")");
                            break;
                        }
                    }
                }
            }
        }
        if (expression.kind == HIRExpressionKind::ConstructTuple && type_exists(expression.type)) {
            const auto &tuple = program.types.records[program.types.resolve_alias(expression.type)];
            if (tuple.kind != HIRType::Kind::Tuple
                || tuple.arguments.size() != expression.arguments.size())
                fail("HIR tuple construction has an invalid type or arity");
            else
                for (std::size_t i = 0; i < tuple.arguments.size(); ++i)
                    if (expression.arguments[i].value >= program.expressions.size()
                        || !program.types.equivalent(
                            expression.arguments[i].parameter_type, tuple.arguments[i].type_id())
                        || !program.types.equivalent(
                            program.expressions[expression.arguments[i].value].type,
                            tuple.arguments[i].type_id()))
                        fail("HIR tuple component has an incompatible type");
        }
        if (expression.call_argument_expansion
            && (expression.kind != HIRExpressionKind::Index || !expression.tuple_index))
            fail("HIR call-argument expansion has no tuple projection");
        if (expression.tuple_index) {
            if (expression.kind != HIRExpressionKind::Index || !expression.operand
                || *expression.operand >= program.expressions.size())
                fail("HIR tuple projection has an invalid operand");
            else {
                const auto &tuple = program.types.records[program.types.resolve_alias(
                    program.expressions[*expression.operand].type)];
                if (tuple.kind != HIRType::Kind::Tuple
                    || *expression.tuple_index >= tuple.arguments.size()
                    || !program.types.equivalent(
                        expression.type, tuple.arguments[*expression.tuple_index].type_id()))
                    fail("HIR tuple projection has an invalid component");
            }
        }
        if (expression.location.has_value()) {
            const auto &path = *expression.location;
            if (!type_exists(path.root_type) || !type_exists(path.result_type)
                || path.result_type != expression.type) {
                fail("HIR location path type does not match its expression at expression "
                    + std::to_string(expression.id) + " (path=" + std::to_string(path.result_type)
                    + ", expr=" + std::to_string(expression.type) + ")");
            }
            if (path.root.kind == HIRLocationRoot::Kind::Global) {
                const auto id = path.root.declaration;
                if (!id || !declaration_exists(*id)
                    || program.declarations[*id].kind != HIRDeclarationKind::Global
                    || program.declarations[*id].type != path.root_type)
                    fail("HIR global location has an invalid declaration or type");
            }
            if (path.root.kind == HIRLocationRoot::Kind::Temporary
                && (!path.root.initializer.has_value()
                    || *path.root.initializer >= program.expressions.size())) {
                fail("HIR temporary location has no valid initializer");
            }
            if (path.root.kind != HIRLocationRoot::Kind::Indirect
                && path.root.kind != HIRLocationRoot::Kind::Temporary
                && (!path.root.declaration.has_value()
                    || !declaration_exists(*path.root.declaration))) {
                fail("HIR location path has an invalid root declaration");
            }
            for (const auto &projection : path.projections) {
                if ((projection.kind == HIRLocationProjection::Kind::Field
                        || projection.kind == HIRLocationProjection::Kind::EnumPayload)
                    && !declaration_exists(projection.declaration))
                    fail("HIR location path has an invalid projection");
            }
        }
        for (const auto argument : expression.arguments) {
            if (argument.value >= program.expressions.size()
                || !type_exists(argument.parameter_type)) {
                fail("HIR argument has an invalid value or parameter type");
            }
        }
        if (expression.effect_operation.has_value()
            && (expression.kind != HIRExpressionKind::Perform || !expression.effect_type.has_value()
                || !type_exists(*expression.effect_type)))
            fail("HIR effect operation has no valid effect type");
        if (expression.kind == HIRExpressionKind::Call && !expression.resolved_call)
            fail("HIR call has no resolved target");
        if (expression.resolved_call && expression.resolved_call->interface_call) {
            const auto &requirement = *expression.resolved_call->interface_call;
            if (expression.resolved_call->kind != HIRCallTarget::Kind::Interface
                || !requirement.valid_dispatch(program.types)
                || !type_exists(requirement.return_type))
                fail("HIR interface call has an invalid dispatch or result");
            if (expression.arguments.size() != requirement.parameter_types.size())
                fail("HIR interface call argument count does not match its requirement");
            for (std::size_t i = 0; i < requirement.parameter_types.size(); ++i)
                if (!type_exists(requirement.parameter_types[i])
                    || (i < expression.arguments.size()
                        && !program.types.equivalent(expression.arguments[i].parameter_type,
                            requirement.parameter_types[i])))
                    fail("HIR interface call parameter type does not match its requirement");
            for (const auto effect : requirement.uses_bounds)
                if (!type_exists(effect))
                    fail("HIR interface requirement has an invalid uses bound");
            if (requirement.generic_arguments.size() != requirement.generic_parameters.size())
                fail("HIR interface call has an incomplete method type-argument list");
            for (std::size_t index = 0; index < std::min(requirement.generic_arguments.size(),
                                            requirement.generic_parameters.size());
                ++index) {
                const auto &argument = requirement.generic_arguments[index];
                const auto &parameter = requirement.generic_parameters[index];
                const bool type_parameter = parameter.kind == GenericParameter::Kind::Type;
                if (parameter.variadic) {
                    if (!argument.is_pack()
                        || std::ranges::any_of(
                            argument.pack(), [&](const GenericArgument &element) {
                                return !type_parameter || !element.is_type()
                                    || !type_exists(element.type_id());
                            }))
                        fail("HIR interface call has an invalid method type argument");
                } else if (type_parameter != argument.is_type()
                    || (argument.is_type() && !type_exists(argument.type_id())))
                    fail("HIR interface call has an invalid method type argument");
            }
        }
        if (expression.resolved_call.has_value() && !expression.resolved_call->interface_call
            && !function_exists(expression.resolved_call->function)) {
            fail("HIR call has an invalid target");
        }
        if (expression.kind == HIRExpressionKind::IndirectCall) {
            if (!expression.operand || *expression.operand >= program.expressions.size()) {
                fail("HIR indirect call has no function pointer");
            } else {
                const auto &signature = program.types.records[program.types.resolve_alias(
                    program.expressions[*expression.operand].type)];
                if ((signature.kind != HIRType::Kind::CFunction
                        && signature.kind != HIRType::Kind::Function)
                    || signature.arguments.empty()) {
                    fail("HIR indirect call requires a C function pointer");
                } else {
                    const auto count = signature.arguments.size() - 1;
                    if (expression.arguments.size() < count
                        || (!signature.c_variadic && expression.arguments.size() != count)
                        || !program.types.equivalent(
                            expression.type, signature.arguments.front().type_id()))
                        fail("HIR indirect call does not match its signature");
                    for (std::size_t index = 0;
                        index < count && index < expression.arguments.size(); ++index)
                        if (!program.types.equivalent(expression.arguments[index].parameter_type,
                                signature.arguments[index + 1].type_id()))
                            fail("HIR indirect call argument type mismatch");
                }
            }
        }
        if (expression.kind == HIRExpressionKind::FunctionAddress
            && (!expression.resolved_call || !function_exists(expression.resolved_call->function)
                || (program.types.records[program.types.resolve_alias(expression.type)].kind
                        != HIRType::Kind::CFunction
                    && program.types.records[program.types.resolve_alias(expression.type)].kind
                        != HIRType::Kind::Function)))
            fail("HIR function address requires a native function and pointer type");
        if (expression.kind == HIRExpressionKind::Call && expression.resolved_call.has_value()
            && !expression.resolved_call->interface_call) {
            const auto function = std::find_if(
                program.functions.begin(), program.functions.end(), [&](const HIRFunction &item) {
                    return item.id == expression.resolved_call->function;
                });
            if (function != program.functions.end()) {
                const auto &generic_arguments = expression.resolved_call->arguments;
                if (generic_arguments.size() != function->generic_parameters.size())
                    fail("HIR call has an incomplete generic type-argument list");
                for (std::size_t index = 0; index < generic_arguments.size(); ++index) {
                    const auto &generic_argument = generic_arguments[index];
                    const auto &parameter = function->generic_parameters[index];
                    if (parameter.variadic) {
                        if (!generic_argument.is_pack()
                            || std::ranges::any_of(
                                generic_argument.pack(), [&](const GenericArgument &element) {
                                    return parameter.kind != GenericParameter::Kind::Type
                                        || !element.is_type() || !type_exists(element.type_id());
                                }))
                            fail("HIR call has an invalid generic argument sequence");
                        continue;
                    }
                    const auto *type_argument = std::get_if<TypeId>(&generic_argument.value);
                    const bool value_parameter = index < function->generic_parameters.size()
                        && function->generic_parameters[index].kind != GenericParameter::Kind::Type;
                    if ((value_parameter && type_argument != nullptr)
                        || (!value_parameter && type_argument == nullptr)
                        || (type_argument != nullptr && !type_exists(*type_argument)))
                        fail("HIR call has an invalid generic argument");
                }
                if (expression.arguments.size() < function->parameters.size()
                    || (!function->c_variadic
                        && expression.arguments.size() != function->parameters.size())) {
                    fail("HIR call argument count does not match its target");
                }
            }
        }
        if (expression.kind == HIRExpressionKind::AddressOf
            && (!expression.operand.has_value()
                || *expression.operand >= program.expressions.size())) {
            fail("HIR location operation has no valid operand");
        }
        if (expression.kind == HIRExpressionKind::Read
            && expression.category == HIRValueCategory::Location
            && !expression.location.has_value()) {
            fail("HIR Location expression has no LocationPath");
        }
        if (expression.kind == HIRExpressionKind::AddressOf && expression.operand.has_value()
            && (expression.operand.value() >= program.expressions.size()
                || (program.expressions[expression.operand.value()].category
                        != HIRValueCategory::Location
                    && (program.expressions[expression.operand.value()].category
                            != HIRValueCategory::Never
                        || expression.category != HIRValueCategory::Never)))) {
            fail(std::format("HIR location operation operand is not a Location expression: expr {} "
                             "operand {} kind {} category {}",
                expression.id, *expression.operand,
                static_cast<int>(program.expressions[expression.operand.value()].kind),
                static_cast<int>(program.expressions[expression.operand.value()].category)));
        }
        if (expression.kind == HIRExpressionKind::AddressOf && expression.operand
            && *expression.operand < program.expressions.size()) {
            const auto &operand = program.expressions[*expression.operand];
            const auto &pointer
                = program.types.records[program.types.resolve_alias(expression.type)];
            if (operand.location && operand.location->read_only && !pointer.read_only)
                fail("HIR address operation discards read-only access");
        }
        if (expression.kind == HIRExpressionKind::Panic
            && expression.category != HIRValueCategory::Never) {
            fail("HIR panic does not have Never category");
        }
        if (expression.kind == HIRExpressionKind::Print
            && (!expression.operand.has_value() || *expression.operand >= program.expressions.size()
                || expression.arguments.size() != 1
                || expression.arguments.front().value != *expression.operand
                || expression.arguments.front().parameter_type
                    != program.expressions[*expression.operand].type)) {
            fail("HIR print has no valid operand");
        }
    }
    for (const auto &statement : program.statements) {
        if (statement.kind == HIRStatementKind::Assignment && statement.expression
            && *statement.expression < program.expressions.size()) {
            const auto &target = program.expressions[*statement.expression];
            if (target.location && target.location->read_only && !statement.is_initialization)
                fail("HIR assignment targets a read-only location");
        }
        if (statement.is_initialization
            && (statement.kind != HIRStatementKind::Assignment
                || statement.assignment_operator != ScalarOperator::None))
            fail("HIR initialization has an invalid statement kind or operator");
        if (statement.assignment_operator != ScalarOperator::None) {
            if (statement.kind != HIRStatementKind::Assignment
                || statement.assignment_operator < ScalarOperator::Add
                || statement.assignment_operator > ScalarOperator::ShiftRight
                || !statement.expression || !statement.second_expression
                || *statement.expression >= program.expressions.size()
                || *statement.second_expression >= program.expressions.size())
                fail("HIR compound assignment has invalid operands or operator");
            else if (program.expressions[*statement.expression].category == HIRValueCategory::Value)
                fail("HIR compound assignment requires a location destination");
        }
        if (statement.kind == HIRStatementKind::CompileTimeExpansion) {
            if (statement.expansion_input
                && (!statement.expression || *statement.expression >= program.expressions.size()
                    || !declaration_exists(statement.expansion_input->declaration)
                    || !type_exists(statement.expansion_input->type))) {
                fail("HIR tuple expansion has no valid input");
            } else {
                if (statement.expansion_input) {
                    const auto tuple_type = program.types.resolve_alias(
                        program.expressions[*statement.expression].type);
                    const auto input_type
                        = program.types.resolve_alias(statement.expansion_input->type);
                    if (tuple_type >= program.types.records.size()
                        || input_type >= program.types.records.size()
                        || program.types.records[tuple_type].kind != HIRType::Kind::Tuple
                        || !program.types.equivalent(statement.expansion_input->type,
                            program.expressions[*statement.expression].type)
                        || statement.expansion.size()
                            != program.types.records[tuple_type].arguments.size()) {
                        fail("HIR tuple expansion shape does not match its input");
                    }
                }
                for (std::size_t index = 0; index < statement.expansion.size(); ++index) {
                    const auto &iteration = statement.expansion[index];
                    if (iteration.item.has_value() != iteration.item_value.has_value()) {
                        fail("HIR tuple expansion item binding is incomplete");
                    } else if (iteration.item) {
                        const auto &item = *iteration.item;
                        if (!declaration_exists(item.declaration) || !type_exists(item.type)
                            || *iteration.item_value >= program.expressions.size()
                            || !program.types.equivalent(
                                item.type, program.expressions[*iteration.item_value].type)
                            || (statement.expansion_input
                                && (program.expressions[*iteration.item_value].kind
                                        != HIRExpressionKind::Index
                                    || program.expressions[*iteration.item_value].tuple_index
                                        != index))) {
                            fail("HIR tuple expansion item has an invalid projection");
                        }
                    }
                    for (const auto child : iteration.body)
                        if (child >= program.statements.size())
                            fail("HIR tuple expansion has an invalid body statement");
                }
            }
        } else if (statement.expansion_input || !statement.expansion.empty()) {
            fail("HIR tuple expansion data appears on another statement kind");
        }
        if (statement.kind != HIRStatementKind::Defer)
            continue;
        if (!statement.expression || *statement.expression >= program.expressions.size()) {
            fail("HIR defer requires a call expression");
            continue;
        }
        const auto kind = program.expressions[*statement.expression].kind;
        if (kind != HIRExpressionKind::Call && kind != HIRExpressionKind::Perform
            && kind != HIRExpressionKind::IndirectCall && kind != HIRExpressionKind::Print
            && kind != HIRExpressionKind::Panic)
            fail("HIR defer requires an executable call");
    }
    for (const auto &function : program.functions) {
        if (!declaration_exists(function.declaration) || !type_exists(function.return_type)) {
            fail("HIR function has an invalid declaration or return type");
        }
        for (const auto &parameter : function.generic_parameters)
            if (parameter.constant_type && !type_exists(*parameter.constant_type))
                fail("HIR function has an invalid constraint type");
        if (function.external_symbol.has_value() && !function.generic_parameters.empty())
            fail("HIR external declaration must have a concrete signature");
        std::unordered_set<SymbolId> generic_parameters;
        for (std::size_t index = 0; index < function.generic_parameters.size(); ++index) {
            const auto &parameter = function.generic_parameters[index];
            if (!generic_parameters.insert(parameter.symbol).second)
                fail("HIR function has duplicate generic parameters");
            if (!parameter.variadic)
                continue;
            if (index + 1 != function.generic_parameters.size()
                || parameter.kind != GenericParameter::Kind::Type || function.parameters.empty()
                || !type_exists(function.parameters.back().type)) {
                fail("HIR function has an invalid variadic generic parameter");
                continue;
            }
            if (program.types.records[function.parameters.back().type].parameter
                != parameter.symbol)
                fail("HIR variadic generic parameter is not the final parameter type");
        }
        for (auto bound : function.constraints.interfaces()) {
            if (!type_exists(bound.subject) || !type_exists(bound.interface)
                || !generic_parameters.contains(program.types.records[bound.subject].parameter)
                || program.types.records[bound.interface].declaration_kind
                    != TypeDecl::Kind::Interface)
                fail("HIR function has an invalid interface predicate");
        }
        for (const auto &obligation : type_queries(function.constraints)) {
            if (obligation.origins.empty()
                || obligation.any_type_operand([&](TypeId id) { return !type_exists(id); })) {
                fail("HIR function has an invalid generic type obligation");
                continue;
            }
            std::unordered_set<TypeId> visited;
            const auto mentions_parameter = [&](TypeId id, const auto &self) -> bool {
                if (id >= program.types.records.size() || !visited.insert(id).second)
                    return false;
                const auto &type = program.types.records[id];
                if ((type.parameter != 0 && generic_parameters.contains(type.parameter))
                    || (type.array_length && type.array_length->dependent()))
                    return true;
                return std::ranges::any_of(type.arguments, [&](const GenericArgument &argument) {
                    return argument.is_type() ? self(argument.type_id(), self)
                                              : argument.constant().dependent();
                });
            };
            if (function.generic_parameters.empty() || !obligation.any_type_operand([&](TypeId id) {
                    return mentions_parameter(id, mentions_parameter);
                }))
                fail("HIR type obligation is not dependent on a generic parameter");
        }
        for (const auto effect : function.effect_bounds)
            if (!type_exists(effect))
                fail("HIR function has an invalid effect bound");
        for (const auto statement : function.body) {
            if (statement >= program.statements.size())
                fail("HIR function references an invalid statement");
        }
    }
    if (result.diagnostics.empty())
        result.verified.reset(new VerifiedHIR(HIRProgram { program }));
    return result;
}

MirProgram MirBuilder::lower(const VerifiedHIR &verified)
{
    const auto &program = verified.program();
    MirProgram result;
    result.types = program.types;
    result.instances = program.instances;
    result.lifetimes = program.lifetimes.regions;
    result.test_mode = program.test_mode;
    result.declarations.reserve(program.declarations.size());
    for (const auto &source : program.declarations) {
        result.declarations.push_back({ source.id, static_cast<MirDeclarationKind>(source.kind),
            source.name, source.file_index, source.parent, source.type, source.span,
            source.read_only, source.declared_alignment });
    }
    for (const auto &function : program.functions) {
        auto lowered = FunctionLowerer(program, function, result).lower();
        lowered.generic_parameters = function.generic_parameters;
        lowered.constraints = function.constraints;
        result.functions.push_back(std::move(lowered));
    }
    return result;
}

static std::vector<TypeId> suspending_effects(const HIRTypeTable &types, const HIRType &signature)
{
    std::vector<TypeId> effects;
    if (signature.kind == HIRType::Kind::Function)
        for (const auto effect : signature.function_effects)
            if (types.records[types.resolve_alias(effect)].effect_kind
                == HIRType::EffectKind::Ordinary)
                effects.push_back(effect);
    return effects;
}

static bool has_suspending_effects(const HIRTypeTable &types, const std::vector<TypeId> &effects)
{
    // A function can still need a continuation for effects handled inside it.
    // Callers need one only when the callee's public row can escape outward.
    return std::ranges::any_of(effects, [&](TypeId effect) {
        return effect < types.records.size()
            && types.records[types.resolve_alias(effect)].effect_kind
            == HIRType::EffectKind::Ordinary;
    });
}

static bool effect_has_deferred_operation(const HIRTypeTable &types, TypeId effect)
{
    if (effect >= types.records.size())
        return false;
    const auto &record = types.records[types.resolve_alias(effect)];
    return std::ranges::any_of(record.interface_methods,
        [](const HIRInterfaceMethod &method) { return method.is_suspending; });
}

static bool has_deferred_effects(const HIRTypeTable &types, const std::vector<TypeId> &effects)
{
    return std::ranges::any_of(
        effects, [&](TypeId effect) { return effect_has_deferred_operation(types, effect); });
}

static bool is_deferred_operation(
    const HIRTypeTable &types, TypeId effect, std::string_view operation)
{
    if (effect >= types.records.size())
        return false;
    const auto &record = types.records[types.resolve_alias(effect)];
    const auto found
        = std::ranges::find(record.interface_methods, operation, &HIRInterfaceMethod::name);
    return found != record.interface_methods.end() && found->is_suspending;
}

void analyze_mir_continuations(MirProgram &program)
{
    std::unordered_map<FunctionId, const MirFunction *> functions;
    functions.reserve(program.functions.size());
    for (const auto &function : program.functions)
        functions.emplace(function.id, &function);
    std::unordered_map<FunctionId, std::unordered_map<NodeId, std::vector<TypeId>>>
        indirect_effects;
    for (const auto &function : program.functions) {
        std::unordered_map<ValueId, TypeId> values;
        for (const auto &block : function.blocks) {
            for (auto p : block.parameters)
                values.emplace(p.value, p.type);
            for (const auto &instruction : block.instructions)
                if (instruction.result)
                    values.emplace(*instruction.result, instruction.type);
        }
        for (const auto &block : function.blocks)
            for (const auto &instruction : block.instructions)
                if (instruction.opcode == MirOpcode::IndirectCall
                    && !instruction.operands.empty()) {
                    const auto &type = program.types.records[program.types.resolve_alias(
                        values.at(instruction.operands.front()))];
                    if (auto effects = suspending_effects(program.types, type); !effects.empty())
                        indirect_effects[function.id].emplace(instruction.id, std::move(effects));
                }
    }
    std::unordered_set<FunctionId> suspending_functions;
    for (const auto &function : program.functions)
        for (const auto &block : function.blocks)
            for (const auto &instruction : block.instructions)
                if (indirect_effects[function.id].contains(instruction.id)
                    || instruction.opcode == MirOpcode::Perform
                    || instruction.opcode == MirOpcode::Resume
                    || (instruction.opcode == MirOpcode::HandleBegin
                        && !instruction.handler_bindings.empty()))
                    suspending_functions.insert(function.id);
    bool functions_changed = true;
    while (functions_changed) {
        functions_changed = false;
        for (auto &function : program.functions) {
            if (suspending_functions.contains(function.id))
                continue;
            for (const auto &block : function.blocks)
                for (const auto &instruction : block.instructions)
                    if (instruction.opcode == MirOpcode::Call && instruction.callee.has_value()
                        && suspending_functions.contains(*instruction.callee)) {
                        const auto callee = functions.find(*instruction.callee);
                        if (callee != functions.end()
                            && has_suspending_effects(program.types, callee->second->effect_bounds))
                            functions_changed |= suspending_functions.insert(function.id).second;
                    }
        }
    }
    std::unordered_set<FunctionId> persistent_continuations;
    std::unordered_set<FunctionId> control_handlers;
    for (const auto &function : program.functions)
        if (std::ranges::any_of(function.blocks, [](const MirBlock &block) {
                return std::ranges::any_of(
                    block.instructions, [](const MirInstruction &instruction) {
                        return instruction.opcode == MirOpcode::Resume;
                    });
            }))
            control_handlers.insert(function.id);
    for (const auto &function : program.functions) {
        for (const auto &block : function.blocks) {
            for (const auto &instruction : block.instructions) {
                if (instruction.opcode == MirOpcode::Perform && instruction.effect_type
                    && instruction.effect_operation
                    && is_deferred_operation(
                        program.types, *instruction.effect_type, *instruction.effect_operation)) {
                    persistent_continuations.insert(function.id);
                }
                if (instruction.opcode == MirOpcode::IndirectCall
                    && !instruction.operands.empty()) {
                    const auto found = indirect_effects[function.id].find(instruction.id);
                    if (found != indirect_effects[function.id].end()
                        && has_deferred_effects(program.types, found->second))
                        persistent_continuations.insert(function.id);
                }
                if (instruction.opcode == MirOpcode::HandleBegin) {
                    for (const auto &binding : instruction.handler_bindings) {
                        for (const auto &operation : binding.operations) {
                            if (control_handlers.contains(operation.function)
                                && is_deferred_operation(
                                    program.types, binding.effect_type, operation.name)) {
                                persistent_continuations.insert(function.id);
                                persistent_continuations.insert(operation.function);
                            }
                        }
                    }
                }
                if (instruction.interface_call
                    && has_deferred_effects(program.types, instruction.interface_call->uses_bounds))
                    persistent_continuations.insert(function.id);
                if (instruction.opcode == MirOpcode::Call && instruction.callee) {
                    const auto callee = functions.find(*instruction.callee);
                    if (callee != functions.end()
                        && has_deferred_effects(program.types, callee->second->effect_bounds))
                        persistent_continuations.insert(function.id);
                }
            }
        }
    }
    functions_changed = true;
    while (functions_changed) {
        functions_changed = false;
        for (const auto &function : program.functions) {
            if (persistent_continuations.contains(function.id))
                continue;
            for (const auto &block : function.blocks) {
                for (const auto &instruction : block.instructions) {
                    if (instruction.opcode == MirOpcode::Call && instruction.callee
                        && persistent_continuations.contains(*instruction.callee)) {
                        functions_changed |= persistent_continuations.insert(function.id).second;
                    }
                }
            }
        }
    }
    for (auto &function : program.functions) {
        function.has_continuation = suspending_functions.contains(function.id);
        function.requires_persistent_continuation = persistent_continuations.contains(function.id);
        // Synchronous cleanups cannot enter this suspension-only dispatcher.
        if (!function.has_continuation && function.unwind_entry) {
            std::unordered_set<BlockId> normal_blocks;
            std::vector<BlockId> normal_pending { 0 };
            while (!normal_pending.empty()) {
                const auto id = normal_pending.back();
                normal_pending.pop_back();
                if (!normal_blocks.insert(id).second)
                    continue;
                const auto block = std::ranges::find(function.blocks, id, &MirBlock::id);
                if (block != function.blocks.end() && block->terminator)
                    for (const auto &successor : block->terminator->successors)
                        normal_pending.push_back(successor.target);
            }
            std::unordered_set<BlockId> unwind_blocks;
            std::vector<BlockId> pending { *function.unwind_entry };
            while (!pending.empty()) {
                const auto id = pending.back();
                pending.pop_back();
                if (normal_blocks.contains(id) || !unwind_blocks.insert(id).second)
                    continue;
                const auto block = std::ranges::find(function.blocks, id, &MirBlock::id);
                if (block == function.blocks.end() || !block->terminator)
                    continue;
                for (const auto &successor : block->terminator->successors)
                    pending.push_back(successor.target);
            }
            std::erase_if(function.blocks,
                [&](const MirBlock &block) { return unwind_blocks.contains(block.id); });
            function.unwind_entry.reset();
            function.unwind_target.reset();
            function.unwind_result.reset();
            function.unwind_result_size.reset();
        }
        function.requires_effect_context = function.has_continuation
            || function.role == FunctionRole::Handler
            || (indirect_effects.contains(function.id)
                && !indirect_effects.at(function.id).empty());
        function.continuation_points.clear();
        const auto may_suspend = [&](const MirInstruction &instruction) {
            if (indirect_effects[function.id].contains(instruction.id)
                || instruction.opcode == MirOpcode::Perform
                || instruction.opcode == MirOpcode::Resume
                || (instruction.opcode == MirOpcode::HandleEnd
                    && suspending_functions.contains(function.id)))
                return true;
            if (instruction.opcode != MirOpcode::Call || !instruction.callee.has_value()
                || !suspending_functions.contains(*instruction.callee))
                return false;
            const auto callee = functions.find(*instruction.callee);
            return callee != functions.end()
                && has_suspending_effects(program.types, callee->second->effect_bounds);
        };
        BlockId next_block = 0;
        EdgeId next_edge = 0;
        for (const auto &block : function.blocks) {
            next_block = std::max(next_block, static_cast<BlockId>(block.id + 1));
            if (block.terminator.has_value())
                for (const auto &edge : block.terminator->successors)
                    next_edge = std::max(next_edge, static_cast<EdgeId>(edge.id + 1));
        }
        for (std::size_t block_index = 0; block_index < function.blocks.size(); ++block_index) {
            auto &block = function.blocks[block_index];
            for (std::size_t index = 1; index < block.instructions.size(); ++index) {
                if (block.instructions[index].opcode != MirOpcode::HandleEnd)
                    continue;
                MirBlock boundary;
                boundary.id = next_block++;
                boundary.scope_depth = block.scope_depth;
                boundary.span = block.span;
                boundary.instructions.insert(boundary.instructions.end(),
                    std::make_move_iterator(
                        block.instructions.begin() + static_cast<std::ptrdiff_t>(index)),
                    std::make_move_iterator(block.instructions.end()));
                block.instructions.erase(
                    block.instructions.begin() + static_cast<std::ptrdiff_t>(index),
                    block.instructions.end());
                boundary.terminator = std::move(block.terminator);
                MirTerminator branch;
                branch.kind = MirTerminatorKind::Branch;
                branch.span = boundary.instructions.front().span;
                branch.successors.push_back({ next_edge++, boundary.id, MirEdgeKind::Normal,
                    std::nullopt, { }, branch.span });
                block.terminator = std::move(branch);
                function.blocks.push_back(std::move(boundary));
                break;
            }
        }
        std::unordered_map<NodeId, BlockId> resume_blocks;
        for (std::size_t block_index = 0; block_index < function.blocks.size(); ++block_index) {
            auto &block = function.blocks[block_index];
            for (std::size_t index = 0; index < block.instructions.size(); ++index) {
                if (!may_suspend(block.instructions[index]))
                    continue;
                MirBlock continuation;
                continuation.id = next_block++;
                continuation.scope_depth = block.scope_depth;
                continuation.span = block.span;
                continuation.instructions.insert(continuation.instructions.end(),
                    std::make_move_iterator(
                        block.instructions.begin() + static_cast<std::ptrdiff_t>(index) + 1),
                    std::make_move_iterator(block.instructions.end()));
                block.instructions.erase(
                    block.instructions.begin() + static_cast<std::ptrdiff_t>(index) + 1,
                    block.instructions.end());
                continuation.terminator = std::move(block.terminator);
                MirTerminator branch;
                branch.kind = MirTerminatorKind::Branch;
                branch.span = block.instructions[index].span;
                branch.successors.push_back({ next_edge++, continuation.id, MirEdgeKind::Normal,
                    std::nullopt, { }, branch.span });
                block.terminator = std::move(branch);
                resume_blocks.emplace(block.instructions[index].id, continuation.id);
                function.blocks.push_back(std::move(continuation));
                break;
            }
        }
        std::unordered_map<BlockId, const MirBlock *> blocks;
        std::unordered_map<ValueId, std::pair<BlockId, std::size_t>> definitions;
        std::unordered_map<ValueId, TypeId> types;
        for (const auto &block : function.blocks) {
            blocks.emplace(block.id, &block);
            for (const auto &parameter : block.parameters) {
                definitions.emplace(parameter.value,
                    std::pair { block.id, std::numeric_limits<std::size_t>::max() });
                types.emplace(parameter.value, parameter.type);
            }
            for (std::size_t index = 0; index < block.instructions.size(); ++index) {
                const auto &instruction = block.instructions[index];
                if (instruction.result.has_value()) {
                    definitions.emplace(*instruction.result, std::pair { block.id, index });
                    types.emplace(*instruction.result, instruction.type);
                }
            }
        }
        const MirControlFlow flow(function);
        const auto invalid_slot = std::numeric_limits<SlotId>::max();
        std::vector<SlotId> slot_roots(function.slots.size(), invalid_slot);
        for (const auto &slot : function.slots) {
            const auto root = std::find_if(
                function.slots.begin(), function.slots.end(), [&](const MirSlot &candidate) {
                    return candidate.root_kind == slot.root_kind
                        && candidate.root_declaration == slot.root_declaration
                        && candidate.projections.empty();
                });
            if (root != function.slots.end())
                slot_roots[slot.id] = root->id;
        }
        const auto continuable_root = [&](SlotId slot) -> std::optional<SlotId> {
            if (slot >= slot_roots.size() || slot_roots[slot] == invalid_slot)
                return std::nullopt;
            const auto root = slot_roots[slot];
            const auto kind = function.slots[root].root_kind;
            if (kind == LocationRootKind::Indirect || kind == LocationRootKind::Global)
                return std::nullopt;
            return root;
        };
        std::unordered_map<BlockId, std::unordered_set<SlotId>> slot_uses;
        std::unordered_map<BlockId, std::unordered_set<SlotId>> slot_definitions;
        std::unordered_map<BlockId, std::unordered_set<SlotId>> live_slots_in;
        std::unordered_map<BlockId, std::unordered_set<SlotId>> live_slots_out;
        for (const auto &block : function.blocks) {
            auto &uses = slot_uses[block.id];
            auto &definitions_for_block = slot_definitions[block.id];
            for (const auto &instruction : block.instructions) {
                for (const auto slot : instruction.slots)
                    if (const auto root = continuable_root(slot);
                        root && !definitions_for_block.contains(*root))
                        uses.insert(*root);
                if (!instruction.destination.has_value())
                    continue;
                const auto destination = *instruction.destination;
                const auto root = continuable_root(destination);
                if (!root)
                    continue;
                if (destination == *root)
                    definitions_for_block.insert(*root);
                else if (!definitions_for_block.contains(*root))
                    uses.insert(*root);
            }
            live_slots_in.emplace(block.id, std::unordered_set<SlotId> { });
            live_slots_out.emplace(block.id, std::unordered_set<SlotId> { });
        }
        bool slot_liveness_changed = true;
        while (slot_liveness_changed) {
            slot_liveness_changed = false;
            for (auto &block : std::views::reverse(function.blocks)) {
                if (!flow.reachable.contains(block.id))
                    continue;
                auto live_out = std::unordered_set<SlotId> { };
                for (const auto successor : flow.successors.at(block.id)) {
                    const auto &successor_live = live_slots_in.at(successor);
                    live_out.insert(successor_live.begin(), successor_live.end());
                }
                auto live_in = slot_uses.at(block.id);
                for (const auto slot : live_out)
                    if (!slot_definitions.at(block.id).contains(slot))
                        live_in.insert(slot);
                if (live_out != live_slots_out.at(block.id)
                    || live_in != live_slots_in.at(block.id)) {
                    live_slots_out[block.id] = std::move(live_out);
                    live_slots_in[block.id] = std::move(live_in);
                    slot_liveness_changed = true;
                }
            }
        }
        for (const auto &block : function.blocks) {
            for (std::size_t index = 0; index < block.instructions.size(); ++index) {
                const auto &suspension = block.instructions[index];
                if (!may_suspend(suspension))
                    continue;
                std::unordered_set<ValueId> used_after;
                std::unordered_set<SlotId> slots_after;
                const auto collect = [&](const MirBlock &candidate, std::size_t first) {
                    for (std::size_t i = first; i < candidate.instructions.size(); ++i) {
                        for (const auto value : candidate.instructions[i].operands)
                            used_after.insert(value);
                        for (const auto slot : candidate.instructions[i].slots)
                            slots_after.insert(slot);
                        if (candidate.instructions[i].destination.has_value())
                            slots_after.insert(*candidate.instructions[i].destination);
                    }
                    if (candidate.terminator.has_value()) {
                        for (const auto value : candidate.terminator->operands)
                            used_after.insert(value);
                        for (const auto &edge : candidate.terminator->successors)
                            for (const auto value : edge.arguments)
                                used_after.insert(value);
                    }
                };
                collect(block, index + 1);
                for (const auto id : flow.reachable_from(resume_blocks.at(suspension.id)))
                    collect(*blocks.at(id), 0);

                // Slot paths carry SSA dependencies as well as direct instruction operands.
                for (const auto slot : slots_after) {
                    if (slot >= function.slots.size())
                        continue;
                    const auto &path = function.slots[slot];
                    if (path.pointer_value.has_value())
                        used_after.insert(*path.pointer_value);
                    for (const auto &projection : path.projections)
                        if (projection.index.has_value())
                            used_after.insert(*projection.index);
                }

                MirContinuationPoint point;
                point.instruction = suspension.id;
                point.resume_block = resume_blocks.at(suspension.id);
                if (auto found = indirect_effects[function.id].find(suspension.id);
                    found != indirect_effects[function.id].end())
                    point.effects = found->second;
                if (suspension.opcode == MirOpcode::Perform && suspension.effect_type.has_value())
                    point.effects.push_back(*suspension.effect_type);
                if (suspension.opcode == MirOpcode::Call && suspension.callee.has_value()) {
                    const auto callee = std::find_if(program.functions.begin(),
                        program.functions.end(), [&](const MirFunction &candidate) {
                            return candidate.id == *suspension.callee;
                        });
                    if (callee != program.functions.end())
                        point.effects = callee->effect_bounds;
                }
                for (const auto value : used_after) {
                    if (suspension.result == value)
                        continue;
                    const auto definition = definitions.find(value);
                    if (definition == definitions.end())
                        continue;
                    if (!flow.dominates(definition->second.first, block.id))
                        continue;
                    if (definition->second.first == block.id
                        && definition->second.second != std::numeric_limits<std::size_t>::max()
                        && definition->second.second >= index)
                        continue;
                    point.live_values.push_back(value);
                    point.frame_types.push_back(types.at(value));
                }
                std::sort(point.live_values.begin(), point.live_values.end());
                point.live_values.erase(
                    std::unique(point.live_values.begin(), point.live_values.end()),
                    point.live_values.end());
                point.frame_types.clear();
                for (const auto value : point.live_values)
                    point.frame_types.push_back(types.at(value));
                const auto &live_at_resume = live_slots_in.at(point.resume_block);
                point.live_slots.insert(
                    point.live_slots.end(), live_at_resume.begin(), live_at_resume.end());
                std::sort(point.live_slots.begin(), point.live_slots.end());
                for (const auto slot : point.live_slots)
                    point.slot_types.push_back(function.slots[slot].type);
                function.continuation_points.push_back(std::move(point));
            }
        }
    }
    bool context_changed = true;
    while (context_changed) {
        context_changed = false;
        for (auto &function : program.functions) {
            if (function.requires_effect_context)
                continue;
            for (const auto &block : function.blocks)
                for (const auto &instruction : block.instructions)
                    if (instruction.opcode == MirOpcode::Call && instruction.callee.has_value()) {
                        const auto callee = std::ranges::find(
                            program.functions, *instruction.callee, &MirFunction::id);
                        if (callee != program.functions.end() && callee->requires_effect_context)
                            context_changed |= function.requires_effect_context = true;
                    }
        }
    }
}

MirVerificationResult verify_one_shot_continuations(const MirProgram &program)
{
    MirVerificationResult result;
    for (const auto &function : program.functions) {
        if (function.role != FunctionRole::Handler || function.blocks.empty())
            continue;
        MirControlFlow flow(function);
        std::unordered_map<BlockId, const MirBlock *> blocks;
        for (const auto &block : function.blocks)
            blocks.emplace(block.id, &block);
        std::unordered_map<NodeId, BlockId> completions;
        for (const auto &block : function.blocks)
            for (const auto &instruction : block.instructions)
                if (instruction.opcode == MirOpcode::HandleEnd && instruction.handler_scope)
                    completions.emplace(*instruction.handler_scope, block.id);
        std::unordered_map<BlockId, std::vector<BlockId>> exits;
        for (const auto &block : function.blocks)
            for (const auto &instruction : block.instructions) {
                if (instruction.opcode != MirOpcode::HandleBegin || !instruction.handler_scope)
                    continue;
                const auto end = completions.at(*instruction.handler_scope);
                std::vector<BlockId> pending { block.id };
                std::unordered_set<BlockId> visited;
                while (!pending.empty()) {
                    const auto id = pending.back();
                    pending.pop_back();
                    if (id == end || !visited.insert(id).second)
                        continue;
                    exits[id].push_back(end);
                    if (blocks.at(id)->terminator)
                        for (const auto &edge : blocks.at(id)->terminator->successors)
                            pending.push_back(edge.target);
                }
            }
        // Bit 0: fresh; bit 1: consumed; bit 2: repeated consumption.
        std::unordered_map<BlockId, unsigned> incoming;
        incoming[0] = 1;
        std::vector<BlockId> work { 0 };
        std::unordered_set<NodeId> reported;
        while (!work.empty()) {
            const auto id = work.back();
            work.pop_back();
            unsigned state = incoming[id];
            const auto &block = *blocks.at(id);
            unsigned completion_states = 0;
            for (const auto &instruction : block.instructions) {
                if (instruction.opcode == MirOpcode::Perform
                    || instruction.opcode == MirOpcode::Call)
                    completion_states |= state;
                if (instruction.opcode != MirOpcode::Resume)
                    continue;
                state = ((state & 1U) ? 2U : 0U) | ((state & 6U) ? 4U : 0U);
                completion_states |= state;
                if ((state & 4U) && reported.insert(instruction.id).second)
                    result.diagnostics.emplace_back(function.id, id, instruction.span,
                        "control may resume a continuation more than once");
            }
            for (const auto target : exits[id]) {
                const auto merged = incoming[target] | completion_states;
                if (merged != incoming[target]) {
                    incoming[target] = merged;
                    work.push_back(target);
                }
            }
            for (const auto target : flow.successors.at(id)) {
                const auto merged = incoming[target] | state;
                if (merged != incoming[target]) {
                    incoming[target] = merged;
                    work.push_back(target);
                }
            }
        }
    }
    return result;
}

MirVerificationResult MirVerifier::verify(const MirProgram &program)
{
    auto types = program.types;
    MirVerificationResult result;
    std::unordered_map<FunctionId, const MirFunction *> functions;
    functions.reserve(program.functions.size());
    const auto diagnose
        = [&](FunctionId function, BlockId block, SourceSpan span, std::string message) {
              result.diagnostics.emplace_back(function, block, span, std::move(message));
          };
    const auto block_by_id = [](const MirFunction &function, BlockId id) -> const MirBlock * {
        const auto found = std::find_if(function.blocks.begin(), function.blocks.end(),
            [id](const MirBlock &block) { return block.id == id; });
        return found == function.blocks.end() ? nullptr : &*found;
    };
    for (std::size_t index = 0; index < program.declarations.size(); ++index)
        if (program.declarations[index].id != index)
            diagnose(0, 0, program.declarations[index].span,
                "MIR declaration identifiers must be dense and ordered");
    for (auto &error : program.types.validate())
        diagnose(0, 0, { }, std::move(error));
    if (!result.diagnostics.empty())
        return result;
    if (program.error_results.size() != program.error_result_types.size())
        diagnose(0, 0, { }, "MIR error result ABI indexes disagree");
    for (const auto &[result_type, layout] : program.error_results) {
        if (result_type >= program.types.records.size()
            || layout.value >= program.types.records.size()) {
            diagnose(0, 0, { }, "MIR error result ABI refers to an unknown type");
            continue;
        }
        const auto &result = program.types.records[program.types.resolve_alias(result_type)];
        if (result.kind != HIRType::Kind::Named
            || result.declaration_kind != TypeDecl::Kind::Enum) {
            diagnose(0, 0, { }, "MIR error result ABI requires an enum representation");
            continue;
        }
        const auto success
            = std::ranges::find(result.variants, layout.success, &HIRVariant::declaration);
        const auto error
            = std::ranges::find(result.variants, layout.error, &HIRVariant::declaration);
        const auto &logical = program.types.records[program.types.resolve_alias(layout.value)];
        const auto reverse = program.error_result_types.find(layout.value);
        const bool has_success_payload = logical.kind != HIRType::Kind::Never;
        if (success == result.variants.end() || error == result.variants.end()
            || success->payload.has_value() != has_success_payload
            || (success->payload && !program.types.equivalent(*success->payload, layout.value))
            || !error->payload || *error->payload >= program.types.records.size()
            || reverse == program.error_result_types.end() || reverse->second != result_type)
            diagnose(0, 0, { }, "MIR error result ABI has invalid success or error variants");
    }
    for (const auto &[value, result_type] : program.error_result_types) {
        const auto result = program.error_results.find(result_type);
        if (result == program.error_results.end() || result->second.value != value)
            diagnose(0, 0, { }, "MIR error result ABI index has no matching layout");
    }
    for (const auto &function : program.functions) {
        for (const auto &parameter : function.generic_parameters)
            if (parameter.constant_type && *parameter.constant_type >= program.types.records.size())
                diagnose(function.id, 0, { }, "MIR function has an invalid constraint type");
        for (const auto &obligation : type_queries(function.constraints))
            if (obligation.origins.empty() || obligation.any_type_operand([&](TypeId id) {
                    return id >= program.types.records.size();
                }))
                diagnose(function.id, 0,
                    obligation.origins.empty() ? SourceSpan { } : obligation.origins.front(),
                    "MIR function has an invalid type obligation");
        if (function.return_type >= program.types.records.size())
            diagnose(function.id, 0, { }, "MIR function has an unknown return type");
        if (function.logical_return_type) {
            if (*function.logical_return_type >= program.types.records.size()) {
                diagnose(function.id, 0, { }, "MIR function has an unknown logical return type");
            } else if (const auto result = program.error_results.find(function.return_type);
                result == program.error_results.end()
                || result->second.value != *function.logical_return_type) {
                diagnose(function.id, 0, { }, "MIR function has an invalid error result ABI");
            }
        }
        for (const auto effect : function.effect_bounds)
            if (effect >= program.types.records.size())
                diagnose(function.id, 0, { }, "MIR function has an unknown effect bound");
            else if (!program.error_results.empty()
                && program.types.records[program.types.resolve_alias(effect)].effect_kind
                    == HIRType::EffectKind::Error)
                diagnose(function.id, 0, { }, "MIR error effect bound escaped error lowering");
        if (function.external_symbol.has_value()) {
            if (!function.generic_parameters.empty())
                diagnose(
                    function.id, 0, { }, "MIR external declaration must have a concrete signature");
            for (const auto &block : function.blocks)
                if (!block.instructions.empty() || block.terminator.has_value())
                    diagnose(
                        function.id, block.id, block.span, "MIR external declaration has a body");
        }
        if (function.scopes.empty())
            diagnose(function.id, 0, { }, "MIR function has no lexical scope");
        for (std::size_t i = 0; i < function.scopes.size(); ++i) {
            const auto &scope = function.scopes[i];
            if (scope.id != i
                || (i == 0 ? scope.parent.has_value()
                           : !scope.parent.has_value() || *scope.parent >= i))
                diagnose(function.id, 0, { }, "MIR scope tree is invalid");
        }
        std::set<std::pair<LocationRootKind, NodeId>> storage_roots;
        for (std::size_t i = 0; i < function.slots.size(); ++i) {
            const auto &slot = function.slots[i];
            if (slot.projections.empty()
                && !storage_roots.emplace(slot.root_kind, slot.root_declaration).second)
                diagnose(function.id, 0, slot.span, "MIR storage root identity is duplicated");
            if (slot.id != i || slot.type >= program.types.records.size())
                diagnose(function.id, 0, slot.span, "MIR slot identifier or type is invalid");
            if (slot.scope >= function.scopes.size())
                diagnose(function.id, 0, slot.span, "MIR slot has an unknown lexical scope");
            if ((slot.root_kind == LocationRootKind::Indirect) != slot.pointer_value.has_value())
                diagnose(function.id, 0, slot.span, "MIR indirect root requires a pointer value");
            if (slot.root_kind == LocationRootKind::Global) {
                const auto id = slot.root_declaration;
                if (id >= program.declarations.size()
                    || program.declarations[id].kind != MirDeclarationKind::Global
                    || (slot.projections.empty() && program.declarations[id].type != slot.type))
                    diagnose(function.id, 0, slot.span,
                        "MIR global root has an invalid declaration or type");
            }
            if (slot.lifetime && *slot.lifetime >= program.lifetimes.size())
                diagnose(function.id, 0, slot.span, "MIR slot has an unknown object lifetime");
        }
        const bool has_cleanup = !function.cleanups.empty();
        const bool has_cleanup_unwind = function.unwind_entry.has_value();
        if (has_cleanup_unwind != function.unwind_target.has_value()
            || has_cleanup_unwind != function.unwind_result.has_value()
            || has_cleanup_unwind != function.unwind_result_size.has_value()
            || (has_cleanup_unwind && !has_cleanup)
            || (function.has_continuation && has_cleanup && !has_cleanup_unwind))
            diagnose(function.id, 0, { }, "MIR cleanup requires complete unwind state");
        if (function.unwind_entry && !block_by_id(function, *function.unwind_entry))
            diagnose(function.id, 0, { }, "MIR cleanup has an unknown unwind entry");
        for (const auto slot :
            { function.unwind_target, function.unwind_result, function.unwind_result_size })
            if (slot && *slot >= function.slots.size())
                diagnose(function.id, 0, { }, "MIR cleanup has an unknown unwind slot");
        std::unordered_set<SlotId> cleanup_slots;
        for (const auto &cleanup : function.cleanups) {
            if (cleanup.pending >= function.slots.size()
                || !cleanup_slots.insert(cleanup.pending).second
                || cleanup.scope >= function.scopes.size())
                diagnose(function.id, 0, { }, "MIR cleanup has an invalid registration");
            for (const auto slot : cleanup.arguments)
                if (slot >= function.slots.size())
                    diagnose(function.id, 0, { }, "MIR cleanup argument refers to an unknown Slot");
            if (!cleanup.panic) {
                if (function.logical_return_type && cleanup.action)
                    diagnose(function.id, 0, { }, "MIR error lowering retains a cleanup recipe");
                if (!function.logical_return_type && cleanup.action) {
                    const auto action
                        = std::ranges::find_if(function.blocks, [&](const auto &block) {
                              return std::ranges::any_of(
                                  block.instructions, [&](const auto &instruction) {
                                      return instruction.id == *cleanup.action
                                          && (instruction.opcode == MirOpcode::Call
                                              || instruction.opcode == MirOpcode::IndirectCall
                                              || instruction.opcode == MirOpcode::Perform
                                              || instruction.opcode == MirOpcode::Print);
                                  });
                          });
                    if (action == function.blocks.end())
                        diagnose(
                            function.id, 0, { }, "MIR cleanup action is not an executable call");
                }
            }
        }
        std::unordered_set<SlotId> parameters;
        for (const auto slot : function.parameter_slots) {
            if (slot >= function.slots.size() || !parameters.insert(slot).second
                || function.slots[slot].root_kind != LocationRootKind::Parameter
                || !function.slots[slot].projections.empty())
                diagnose(function.id, 0, { }, "MIR function has an invalid parameter slot");
        }
        for (const auto &block : function.blocks) {
            for (const auto &parameter : block.parameters)
                if (parameter.type >= program.types.records.size())
                    diagnose(function.id, block.id, block.span,
                        "MIR block parameter has an unknown type");
            for (const auto &instruction : block.instructions) {
                if (instruction.type >= program.types.records.size())
                    diagnose(function.id, block.id, instruction.span,
                        "MIR instruction has an unknown type");
                if ((instruction.opcode == MirOpcode::Unary
                        && !is_unary_operator(instruction.scalar_operator))
                    || (instruction.opcode == MirOpcode::Binary
                        && !is_mir_binary_operator(instruction.scalar_operator))
                    || ((instruction.opcode != MirOpcode::Unary
                            && instruction.opcode != MirOpcode::Binary)
                        && instruction.scalar_operator != ScalarOperator::None))
                    diagnose(function.id, block.id, instruction.span,
                        "MIR instruction has an invalid scalar operation");
                if (instruction.integer_value && instruction.opcode != MirOpcode::Constant)
                    diagnose(function.id, block.id, instruction.span,
                        "MIR integer literal value is attached to a non-constant instruction");
                if (instruction.constant
                    && std::holds_alternative<MirUninitializedConstant>(*instruction.constant)
                    && instruction.opcode != MirOpcode::Constant)
                    diagnose(function.id, block.id, instruction.span,
                        "MIR uninitialized constant state is attached to a non-constant "
                        "instruction");
                if (instruction.property_projection.has_value()
                        != (instruction.opcode == MirOpcode::PropertyProjection)
                    || (instruction.opcode == MirOpcode::PropertyProjection
                        && (*instruction.property_projection == HIRPropertyProjection::ArrayLength
                            || instruction.constant.has_value())))
                    diagnose(function.id, block.id, instruction.span,
                        "MIR property projection metadata is invalid");
                if (instruction.scope >= function.scopes.size())
                    diagnose(function.id, block.id, instruction.span,
                        "MIR instruction has an unknown lexical scope");
                for (const auto type : { instruction.effect_type,
                         instruction.continuation_result_type, instruction.print_type })
                    if (type.has_value() && *type >= program.types.records.size())
                        diagnose(function.id, block.id, instruction.span,
                            "MIR instruction has an unknown metadata type");
                for (const auto type : instruction.type_operands)
                    if (type >= program.types.records.size())
                        diagnose(function.id, block.id, instruction.span,
                            "MIR instruction has an unknown type argument");
                for (const auto slot : instruction.slots)
                    if (slot >= function.slots.size())
                        diagnose(function.id, block.id, instruction.span,
                            "MIR instruction refers to an unknown Slot");
                if (instruction.destination.has_value()
                    && *instruction.destination >= function.slots.size())
                    diagnose(function.id, block.id, instruction.span,
                        "MIR instruction destination is an unknown Slot");
                std::optional<std::size_t> arity;
                switch (instruction.opcode) {
                case MirOpcode::CleanupTest:
                case MirOpcode::CleanupEnter:
                    if (instruction.slots.size() != 1
                        || !cleanup_slots.contains(instruction.slots.front())
                        || (instruction.opcode == MirOpcode::CleanupTest)
                            != instruction.result.has_value())
                        diagnose(function.id, block.id, instruction.span,
                            "MIR cleanup instruction has an invalid registration or result");
                    arity = 0;
                    break;
                case MirOpcode::Null: {
                    if (instruction.type < types.records.size()) {
                        const auto &type = types.records[types.resolve_alias(instruction.type)];
                        if (type.kind != HIRType::Kind::Pointer && type.kind != HIRType::Kind::Slice
                            && type.kind != HIRType::Kind::CFunction && !type.parameter)
                            diagnose(function.id, block.id, instruction.span,
                                "MIR nil value requires a pointer or slice type");
                    }
                    if (!instruction.result)
                        diagnose(function.id, block.id, instruction.span,
                            "MIR nil value requires a result");
                    arity = 0;
                    break;
                }
                case MirOpcode::Constant:
                case MirOpcode::CallerLocation:
                case MirOpcode::AddressOf:
                case MirOpcode::TypeSize:
                case MirOpcode::TypeAlignment:
                    arity = 0;
                    break;
                case MirOpcode::Initialize:
                case MirOpcode::Assign:
                case MirOpcode::Unary:
                case MirOpcode::Convert:
                case MirOpcode::ArrayToSlice:
                case MirOpcode::PropertyProjection:
                    arity = 1;
                    break;
                case MirOpcode::HandleEnd:
                    if (instruction.operands.size() > 1)
                        diagnose(function.id, block.id, instruction.span,
                            "MIR HandleEnd must have at most one body result");
                    break;
                case MirOpcode::SliceRange:
                    if (instruction.operands.size() != 2 && instruction.operands.size() != 3)
                        diagnose(function.id, block.id, instruction.span,
                            "MIR slice range requires a source, start, and optional end");
                    break;
                case MirOpcode::Binary:
                case MirOpcode::SliceConstruct:
                    arity = 2;
                    break;
                case MirOpcode::Read:
                    arity = instruction.variant.has_value() ? 1 : 0;
                    break;
                default:
                    break;
                }
                if (arity.has_value() && instruction.operands.size() != *arity)
                    diagnose(function.id, block.id, instruction.span,
                        "MIR instruction has an invalid operand count");
                if ((instruction.opcode == MirOpcode::Read
                        || instruction.opcode == MirOpcode::AddressOf)
                    && instruction.slots.size() != 1)
                    diagnose(function.id, block.id, instruction.span,
                        "MIR location operation requires one slot");
                if ((instruction.opcode == MirOpcode::Initialize
                        || instruction.opcode == MirOpcode::Assign)
                    && (!instruction.destination.has_value() || instruction.result.has_value()))
                    diagnose(function.id, block.id, instruction.span,
                        "MIR write requires a destination and no result");
                if (instruction.destination.has_value()
                    && instruction.opcode != MirOpcode::Initialize
                    && instruction.opcode != MirOpcode::Assign)
                    diagnose(function.id, block.id, instruction.span,
                        "MIR storage writes require an explicit initialization or assignment");
                if ((instruction.opcode == MirOpcode::TypeSize
                        || instruction.opcode == MirOpcode::TypeAlignment)
                    && instruction.type_operands.size() != 1)
                    diagnose(function.id, block.id, instruction.span,
                        "MIR layout query requires one type argument");
            }
        }
    }
    if (!result.valid())
        return result;
    // Only by-value dependencies contribute to layout recursion. Pointers and
    // slice descriptors do not embed the representation of their referents.
    std::vector<std::vector<TypeId>> layout_dependencies(program.types.records.size());
    for (const auto &type : program.types.records) {
        auto &dependencies = layout_dependencies[type.id];
        if (type.kind == HIRType::Kind::Tuple) {
            for (const auto &component : type.arguments)
                dependencies.push_back(component.type_id());
            continue;
        }
        if (type.kind == HIRType::Kind::Array && type.arguments.size() == 1) {
            dependencies.push_back(type.arguments.front().type_id());
            continue;
        }
        if (type.kind != HIRType::Kind::Named)
            continue;
        if (type.underlying.has_value())
            dependencies.push_back(*type.underlying);
        for (const auto &field : type.fields)
            dependencies.push_back(field.type);
        for (const auto &variant : type.variants)
            if (variant.payload.has_value())
                dependencies.push_back(*variant.payload);
    }
    std::vector<unsigned char> layout_state(program.types.records.size(), 0);
    for (const auto &type : program.types.records) {
        if (layout_state[type.id] != 0)
            continue;
        std::vector<std::pair<TypeId, std::size_t>> pending { { type.id, 0 } };
        layout_state[type.id] = 1;
        while (!pending.empty()) {
            auto &[id, next] = pending.back();
            if (next == layout_dependencies[id].size()) {
                layout_state[id] = 2;
                pending.pop_back();
                continue;
            }
            const auto dependency = layout_dependencies[id][next++];
            if (layout_state[dependency] == 1)
                diagnose(0, 0, program.types.records[dependency].span,
                    "MIR type has a recursive by-value storage layout");
            else if (layout_state[dependency] == 0) {
                layout_state[dependency] = 1;
                pending.emplace_back(dependency, 0);
            }
        }
    }
    if (!result.valid())
        return result;
    for (const auto &function : program.functions) {
        if (!functions.emplace(function.id, &function).second) {
            diagnose(function.id, 0, { }, "duplicate MIR function identifier");
        }
    }
    const auto lookup_function = [&](FunctionId id) -> const MirFunction * {
        const auto found = functions.find(id);
        return found != functions.end() ? found->second : nullptr;
    };
    for (const auto &function : program.functions) {
        if (function.external_symbol.has_value())
            continue;
        std::unordered_set<EdgeId> edge_ids;
        std::unordered_set<NodeId> instruction_ids;
        struct ValueDefinition {
            TypeId type;
            BlockId block;
            std::size_t index;
        };
        std::unordered_map<ValueId, ValueDefinition> value_definitions;
        std::unordered_map<BlockId, std::size_t> block_indices;
        std::unordered_map<BlockId, std::vector<BlockId>> predecessors;
        std::unordered_map<NodeId, TypeId> handle_scopes;
        std::unordered_set<NodeId> catch_scopes;
        std::unordered_map<NodeId, std::vector<std::pair<BlockId, TypeId>>> handle_ends;

        for (std::size_t index = 0; index < function.blocks.size(); ++index) {
            const auto &block = function.blocks[index];
            if (!block_indices.emplace(block.id, index).second)
                diagnose(function.id, block.id, block.span, "duplicate MIR block identifier");
        }
        if (!block_indices.contains(0))
            diagnose(function.id, 0, { }, "MIR function has no entry block");
        for (const auto &block : function.blocks)
            for (const auto &instruction : block.instructions) {
                if (instruction.opcode == MirOpcode::HandleBegin) {
                    if (!instruction.handler_scope.has_value()
                        || !handle_scopes.emplace(*instruction.handler_scope, instruction.type)
                            .second)
                        diagnose(function.id, block.id, instruction.span,
                            "MIR HandleBegin has a missing or duplicate scope identity");
                } else if (instruction.opcode == MirOpcode::Catch) {
                    if (!instruction.handler_scope
                        || !catch_scopes.insert(*instruction.handler_scope).second)
                        diagnose(function.id, block.id, instruction.span,
                            "MIR catch has a missing or duplicate scope identity");
                } else if (instruction.opcode == MirOpcode::HandleEnd) {
                    if (!instruction.handler_scope.has_value())
                        diagnose(function.id, block.id, instruction.span,
                            "MIR HandleEnd has no handling scope identity");
                    else
                        handle_ends[*instruction.handler_scope].emplace_back(
                            block.id, instruction.type);
                }
            }
        for (const auto &cleanup : function.cleanups)
            for (const auto scope : cleanup.handler_scopes)
                if (!handle_scopes.contains(scope) && !catch_scopes.contains(scope))
                    diagnose(function.id, 0, { }, "MIR cleanup has an unknown handler scope");
        for (const auto &[scope, type] : handle_scopes) {
            const auto ends = handle_ends.find(scope);
            if (ends == handle_ends.end() || ends->second.size() != 1
                || ends->second.front().second != type)
                diagnose(function.id, 0, { },
                    "MIR HandleBegin must have one matching HandleEnd with the same result type");
        }
        for (const auto &block : function.blocks)
            if (block.effect_completion_entry) {
                if (block.instructions.empty()
                    || block.instructions.front().opcode != MirOpcode::HandleEnd
                    || !block.instructions.front().handler_scope.has_value())
                    continue;
                const auto scope = *block.instructions.front().handler_scope;
                if (!handle_scopes.contains(scope)
                    || handle_scopes.at(scope) != block.instructions.front().type)
                    diagnose(function.id, block.id, block.span,
                        "MIR effect completion entry does not match its HandleBegin");
            }
        for (const auto &block : function.blocks)
            for (const auto &instruction : block.instructions)
                if (instruction.opcode == MirOpcode::HandleEnd) {
                    if (instruction.handler_scope.has_value()) {
                        const auto ends = handle_ends.find(*instruction.handler_scope);
                        if (ends != handle_ends.end() && ends->second.size() != 1)
                            diagnose(function.id, block.id, instruction.span,
                                "MIR handling scope has multiple HandleEnd instructions");
                    }
                    if (instruction.operands.empty() != block.effect_completion_entry)
                        diagnose(function.id, block.id, instruction.span,
                            "MIR operandless HandleEnd must be an effect completion entry");
                }
        for (const auto &block : function.blocks) {
            if (block.effect_completion_entry
                && (block.instructions.empty()
                    || block.instructions.front().opcode != MirOpcode::HandleEnd
                    || !block.instructions.front().operands.empty()))
                diagnose(function.id, block.id, block.span,
                    "MIR effect completion entry must begin with an operandless HandleEnd");
            for (const auto &parameter : block.parameters) {
                if (parameter.type >= program.types.records.size()) {
                    diagnose(function.id, block.id, { }, "MIR block parameter has an unknown type");
                }
                if (!value_definitions
                        .try_emplace(parameter.value, parameter.type, block.id,
                            std::numeric_limits<std::size_t>::max())
                        .second)
                    diagnose(function.id, block.id, { }, "duplicate MIR value definition");
            }
            if (!block.terminator.has_value()) {
                diagnose(function.id, block.id, { }, "MIR block has no terminator");
            }
            for (std::size_t instruction_index = 0; instruction_index < block.instructions.size();
                ++instruction_index) {
                const auto &instruction = block.instructions[instruction_index];
                if (instruction.opcode == MirOpcode::HandleEnd
                    && instruction.handler_scope.has_value()) {
                    const auto begin = handle_scopes.find(*instruction.handler_scope);
                    if (begin == handle_scopes.end() || begin->second != instruction.type)
                        diagnose(function.id, block.id, instruction.span,
                            "MIR HandleEnd does not match a HandleBegin scope and result type");
                }
                if (!instruction_ids.insert(instruction.id).second) {
                    diagnose(function.id, block.id, instruction.span,
                        "duplicate MIR instruction identifier");
                }
                if (instruction.type >= program.types.records.size()) {
                    diagnose(function.id, block.id, instruction.span,
                        "MIR instruction has an unknown type");
                }
                for (const auto slot : instruction.slots) {
                    if (slot >= function.slots.size()) {
                        diagnose(function.id, block.id, instruction.span,
                            "MIR instruction refers to an unknown Slot");
                    }
                }
                if (instruction.destination.has_value()
                    && *instruction.destination >= function.slots.size()) {
                    diagnose(function.id, block.id, instruction.span,
                        "MIR instruction destination is an unknown Slot");
                }
                if (instruction.opcode == MirOpcode::ConstructStruct
                    && instruction.members.size() != instruction.operands.size()) {
                    diagnose(function.id, block.id, instruction.span,
                        "MIR structure construction fields do not match operands");
                }
                if (instruction.opcode == MirOpcode::ConstructEnum
                    && instruction.operands.size() > 1) {
                    diagnose(function.id, block.id, instruction.span,
                        "MIR enum construction has too many payload operands");
                }
                if (instruction.opcode == MirOpcode::Print
                    && (!instruction.print_type.has_value()
                        || *instruction.print_type >= program.types.records.size()
                        || instruction.slots.size() + instruction.operands.size() != 1)) {
                    diagnose(function.id, block.id, instruction.span,
                        "MIR print requires one typed source");
                }
                if (instruction.opcode == MirOpcode::Catch) {
                    if (instruction.catch_clauses.empty() || instruction.result
                        || !instruction.operands.empty())
                        diagnose(function.id, block.id, instruction.span,
                            "MIR catch has an invalid clause installation");
                    for (const auto &clause : instruction.catch_clauses) {
                        if (!block_indices.contains(clause.target)
                            || clause.pattern.effect_type >= program.types.records.size()
                            || program.types
                                    .records[program.types.resolve_alias(
                                        clause.pattern.effect_type)]
                                    .effect_kind
                                != HIRType::EffectKind::Error
                            || clause.pattern.operation.empty())
                            diagnose(function.id, block.id, instruction.span,
                                "MIR catch has an invalid error pattern or target");
                    }
                }
                if (instruction.opcode == MirOpcode::HandleBegin) {
                    for (const auto &binding : instruction.handler_bindings) {
                        if (binding.effect_type >= program.types.records.size()
                            || binding.operations.empty())
                            diagnose(function.id, block.id, instruction.span,
                                "MIR handle has an invalid effect binding");
                        for (const auto &operation : binding.operations)
                            if (!functions.contains(operation.function)
                                || operation.entry >= instruction.operands.size()
                                || operation.dereference_receiver)
                                diagnose(function.id, block.id, instruction.span,
                                    "MIR handle has an invalid handler operation");
                    }
                }
                if (instruction.result
                    && !value_definitions
                        .try_emplace(
                            *instruction.result, instruction.type, block.id, instruction_index)
                        .second)
                    diagnose(
                        function.id, block.id, instruction.span, "duplicate MIR value definition");
            }
        }

        const auto slot_type = [&](SlotId id) -> std::optional<TypeId> {
            if (id >= function.slots.size())
                return std::nullopt;
            return function.slots[id].type;
        };
        const auto value_type = [&](ValueId id) -> std::optional<TypeId> {
            const auto found = value_definitions.find(id);
            return found == value_definitions.end() ? std::nullopt
                                                    : std::optional<TypeId> { found->second.type };
        };
        const auto root_slot = [&](const MirSlot &slot) -> const MirSlot * {
            if (slot.projections.empty())
                return &slot;
            const auto found = std::find_if(
                function.slots.begin(), function.slots.end(), [&](const MirSlot &candidate) {
                    return candidate.root_kind == slot.root_kind
                        && candidate.root_declaration == slot.root_declaration
                        && candidate.projections.empty();
                });
            return found == function.slots.end() ? nullptr : &*found;
        };
        const auto representation = [&](TypeId id) {
            std::unordered_set<TypeId> visited;
            while (program.types.records[id].underlying.has_value() && visited.insert(id).second)
                id = *program.types.records[id].underlying;
            return id;
        };
        for (const auto &block : function.blocks) {
            for (const auto &instruction : block.instructions) {
                if (!program.error_results.empty()) {
                    if (instruction.opcode == MirOpcode::Catch)
                        diagnose(function.id, block.id, instruction.span,
                            "MIR catch escaped error lowering");
                    if (instruction.opcode == MirOpcode::Perform && instruction.effect_type
                        && *instruction.effect_type < program.types.records.size()
                        && program.types
                                .records[program.types.resolve_alias(*instruction.effect_type)]
                                .effect_kind
                            == HIRType::EffectKind::Error)
                        diagnose(function.id, block.id, instruction.span,
                            "MIR error operation escaped error lowering");
                    if (instruction.opcode == MirOpcode::HandleBegin
                        && std::ranges::any_of(
                            instruction.handler_bindings, [&](const auto &binding) {
                                return binding.effect_type < program.types.records.size()
                                    && program.types
                                           .records[program.types.resolve_alias(
                                               binding.effect_type)]
                                           .effect_kind
                                    == HIRType::EffectKind::Error;
                            }))
                        diagnose(function.id, block.id, instruction.span,
                            "MIR error catch escaped error lowering");
                }
                if (instruction.opcode != MirOpcode::PropertyProjection)
                    continue;
                if (!instruction.result.has_value() || instruction.operands.size() != 1)
                    continue;
                const auto operand_type = value_type(instruction.operands.front());
                if (!operand_type || *operand_type >= program.types.records.size())
                    continue;
                const auto base_id = representation(*operand_type);
                if (base_id >= program.types.records.size())
                    continue;
                const auto &base = program.types.records[base_id];
                if (base.kind != HIRType::Kind::Slice || base.arguments.size() != 1) {
                    diagnose(function.id, block.id, instruction.span,
                        "MIR property projection requires a slice descriptor");
                    continue;
                }
                const auto result_id = program.types.resolve_alias(instruction.type);
                if (instruction.property_projection == HIRPropertyProjection::SliceLength) {
                    if (result_id >= program.types.records.size()
                        || program.types.records[result_id].name != "usize")
                        diagnose(function.id, block.id, instruction.span,
                            "MIR slice length projection has an invalid result type");
                } else if (instruction.property_projection == HIRPropertyProjection::SlicePointer) {
                    if (result_id >= program.types.records.size())
                        continue;
                    const auto &result = program.types.records[result_id];
                    if (result.kind != HIRType::Kind::Pointer || result.arguments.size() != 1
                        || result.read_only != base.read_only
                        || !types.equivalent(
                            result.arguments.front().type_id(), base.arguments.front().type_id()))
                        diagnose(function.id, block.id, instruction.span,
                            "MIR slice pointer projection has an invalid result type");
                }
            }
        }
        const auto has_open_type = [&](TypeId id) {
            std::unordered_set<TypeId> visited;
            const auto visit = [&](TypeId current, const auto &self) -> bool {
                if (current >= program.types.records.size() || !visited.insert(current).second)
                    return false;
                const auto &type = program.types.records[current];
                if (type.array_length && type.array_length->dependent())
                    return true;
                if (type.parameter != 0
                    && std::ranges::find(
                           function.generic_parameters, type.parameter, &GenericParameter::symbol)
                        != function.generic_parameters.end())
                    return true;
                return std::ranges::any_of(type.arguments, [&](const GenericArgument &argument) {
                    return argument.is_type() ? self(argument.type_id(), self)
                                              : argument.constant().dependent();
                }) || (type.underlying.has_value() && self(*type.underlying, self));
            };
            return visit(id, visit);
        };
        const auto is_integer = [&](TypeId id) { return types.integer_type(id).has_value(); };
        const auto is_boolean = [&](TypeId id) {
            id = types.resolve_alias(id);
            if (id >= program.types.records.size())
                return false;
            const auto &type = program.types.records[id];
            return type.kind == HIRType::Kind::Named
                && type.declaration_kind == TypeDecl::Kind::NewType && !type.underlying.has_value()
                && type.layout.has_value() && type.layout->scalar_boolean;
        };
        ConstraintEvaluator evaluator(types, &program.instances);
        std::unordered_map<TypeId, std::size_t> failed_computations;
        for (const auto &obligation : type_queries(function.constraints)) {
            if (obligation.origins.empty() || obligation.any_type_operand([&](TypeId id) {
                    return id >= program.types.records.size();
                }))
                continue;
            const auto result_state = evaluator.evaluate(obligation);
            const auto failure
                = result_state.failure() ? result_state.failure()->failed_common : std::nullopt;
            if (failure) {
                const auto [entry, inserted]
                    = failed_computations.try_emplace(*failure, result.diagnostics.size());
                if (inserted) {
                    diagnose(function.id, 0, obligation.origins.front(),
                        types.common_type_error(*failure));
                    result.diagnostics.back().related_origins.assign(
                        obligation.origins.begin() + 1, obligation.origins.end());
                } else {
                    auto &diagnostic = result.diagnostics[entry->second];
                    for (const auto &origin : obligation.origins) {
                        const auto same = [&](const SourceSpan &span) {
                            return span.file_index == origin.file_index
                                && span.begin_offset == origin.begin_offset
                                && span.end_offset == origin.end_offset;
                        };
                        if (!same(diagnostic.span)
                            && std::ranges::none_of(diagnostic.related_origins, same))
                            diagnostic.related_origins.push_back(origin);
                    }
                }
                continue;
            }
            if (result_state.failure()) {
                const auto *binary = std::get_if<BinaryTypeConstraint>(&obligation.payload);
                const auto subject = binary
                    ? binary->left
                    : std::get<UnaryTypeConstraint>(obligation.payload).subject;
                diagnose(function.id, 0, obligation.origins.front(),
                    "generic type requirement is not satisfied for `"
                        + program.types.display(subject) + "`");
                result.diagnostics.back().related_origins.assign(
                    obligation.origins.begin() + 1, obligation.origins.end());
            }
        }
        for (const auto &slot : function.slots) {
            const auto *root = root_slot(slot);
            if (root == nullptr) {
                diagnose(function.id, 0, slot.span, "MIR projection has no storage root");
                continue;
            }
            if (slot.scope != root->scope || slot.pointer_value != root->pointer_value)
                diagnose(function.id, 0, slot.span, "MIR projection changes its root identity");
            bool read_only = false;
            if (root->pointer_value.has_value()) {
                const auto pointer = value_type(*root->pointer_value);
                const auto *type = pointer.has_value()
                    ? &program.types.records[types.resolve_alias(*pointer)]
                    : nullptr;
                if (type != nullptr)
                    read_only = type->read_only;
                if (type == nullptr || type->kind != HIRType::Kind::Pointer
                    || type->arguments.size() != 1 || !type->name.empty()
                    || !types.equivalent(type->arguments.front().type_id(), root->type))
                    diagnose(function.id, 0, slot.span,
                        "MIR indirect root pointer has an incompatible pointee type");
            } else if (root->root_kind == LocationRootKind::Local
                || root->root_kind == LocationRootKind::Global
                || root->root_kind == LocationRootKind::Parameter) {
                if (root->root_declaration < program.declarations.size())
                    read_only = program.declarations[root->root_declaration].read_only;
            }
            auto current_type = root->type;
            bool valid = true;
            for (const auto &projection : slot.projections) {
                const auto &type = program.types.records[representation(current_type)];
                if (projection.kind == LocationProjection::Kind::TupleElement) {
                    if (type.kind != HIRType::Kind::Tuple
                        || projection.declaration >= type.arguments.size()) {
                        diagnose(function.id, 0, slot.span,
                            "MIR tuple projection has an invalid component");
                        break;
                    }
                    current_type = type.arguments[projection.declaration].type_id();
                } else if (projection.kind == LocationProjection::Kind::Field) {
                    const auto field = std::find_if(
                        type.fields.begin(), type.fields.end(), [&](const HIRField &candidate) {
                            return candidate.declaration == projection.declaration;
                        });
                    if (field == type.fields.end()) {
                        valid = false;
                        break;
                    }
                    current_type = field->type;
                } else if (projection.kind == LocationProjection::Kind::EnumPayload) {
                    const auto variant = std::find_if(type.variants.begin(), type.variants.end(),
                        [&](const HIRVariant &candidate) {
                            return candidate.declaration == projection.declaration;
                        });
                    if (variant == type.variants.end() || !variant->payload.has_value()) {
                        valid = false;
                        break;
                    }
                    current_type = *variant->payload;
                } else {
                    const auto index = projection.index.has_value() ? value_type(*projection.index)
                                                                    : std::nullopt;
                    const auto *layout
                        = index.has_value() && program.types.records[*index].layout.has_value()
                        ? &*program.types.records[*index].layout
                        : nullptr;
                    const bool invalid_index = layout == nullptr || layout->scalar_boolean
                        || (!layout->scalar_bits.has_value() && !layout->pointer_sized);
                    if ((type.kind != HIRType::Kind::Slice && type.kind != HIRType::Kind::Array)
                        || type.arguments.size() != 1
                        || (invalid_index && (!index.has_value() || !has_open_type(*index)))) {
                        valid = false;
                        break;
                    }
                    const std::optional<TypeId> element = type.arguments.front().type_id();
                    if (!element.has_value()) {
                        valid = false;
                        break;
                    }
                    if (type.kind == HIRType::Kind::Slice)
                        read_only = type.read_only;
                    current_type = *element;
                }
            }
            if (slot.read_only != read_only)
                diagnose(function.id, 0, slot.span, "MIR slot has an incorrect access capability");
            if (!valid
                || (!types.equivalent(current_type, slot.type) && !has_open_type(current_type)
                    && !has_open_type(slot.type)))
                diagnose(function.id, 0, slot.span,
                    "MIR slot projection has an invalid member, index, or result type");
        }
        // Rigid symbols may be equal when the template carries an explicit
        // equality obligation. Use that evidence when verifying its calls.
        std::unordered_map<TypeId, TypeId> equalities;
        const auto representative = [&](TypeId id) {
            id = types.resolve_alias(id);
            while (equalities.contains(id))
                id = equalities.at(id);
            return id;
        };
        const auto assume_equal = [&](TypeId left, TypeId right, const auto &self) -> void {
            const auto a = representative(left);
            const auto b = representative(right);
            if (a == b)
                return;
            equalities.emplace(std::max(a, b), std::min(a, b));
            const auto &x = types.records[a];
            const auto &y = types.records[b];
            if (x.kind != y.kind || x.read_only != y.read_only || x.symbol != y.symbol
                || x.effect_declaration != y.effect_declaration || x.effect_kind != y.effect_kind
                || x.arguments.size() != y.arguments.size())
                return;
            for (std::size_t index = 0; index < x.arguments.size(); ++index)
                if (x.arguments[index].is_type() && y.arguments[index].is_type())
                    self(x.arguments[index].type_id(), y.arguments[index].type_id(), self);
        };
        for (const auto &constraint : type_queries(function.constraints))
            if (const auto *binary = std::get_if<BinaryTypeConstraint>(&constraint.payload);
                binary && binary->kind == BinaryTypeConstraint::Kind::Equal)
                assume_equal(binary->left, binary->right, assume_equal);
        const auto equivalent_under_constraints
            = [&](TypeId left, TypeId right, const auto &self) -> bool {
            if (types.equivalent(left, right) || representative(left) == representative(right))
                return true;
            const auto &a = types.records[types.resolve_alias(left)];
            const auto &b = types.records[types.resolve_alias(right)];
            if (a.kind != b.kind || a.c_variadic != b.c_variadic || a.read_only != b.read_only
                || a.symbol != b.symbol || a.parameter != b.parameter
                || a.effect_declaration != b.effect_declaration || a.effect_kind != b.effect_kind
                || a.arguments.size() != b.arguments.size() || a.array_length != b.array_length)
                return false;
            for (std::size_t index = 0; index < a.arguments.size(); ++index) {
                if (a.arguments[index].is_type() != b.arguments[index].is_type())
                    return false;
                if (a.arguments[index].is_type()) {
                    if (!self(a.arguments[index].type_id(), b.arguments[index].type_id(), self))
                        return false;
                } else if (a.arguments[index].constant() != b.arguments[index].constant()) {
                    return false;
                }
            }
            return true;
        };
        const auto substitute_generic = [&](TypeId type, const MirFunction &callee,
                                            const std::vector<GenericArgument> &arguments) {
            GenericBindings bindings;
            for (std::size_t index = 0;
                index < std::min(callee.generic_parameters.size(), arguments.size()); ++index)
                bindings.bind(callee.generic_parameters[index].symbol, arguments[index]);
            return TypeSubstitution(types, bindings).apply(type);
        };
        const auto validate_value_type
            = [&](FunctionId owner, BlockId block, SourceSpan span, ValueId value, TypeId expected,
                  std::string_view context) {
                  const auto actual = value_type(value);
                  if (actual.has_value() && !types.equivalent(*actual, expected)
                      && !has_open_type(*actual) && !has_open_type(expected)) {
                      diagnose(owner, block, span,
                          "MIR " + std::string(context) + " has type `" + types.display(*actual)
                              + "` but requires `" + types.display(expected) + "`");
                  }
              };
        for (const auto &block : function.blocks) {
            for (const auto &instruction : block.instructions) {
                if (instruction.integer_value && !has_open_type(instruction.type)) {
                    if (!is_integer(instruction.type)) {
                        diagnose(function.id, block.id, instruction.span,
                            "integer literal requires an integer type");
                    } else {
                        const auto &type
                            = program.types.records[types.resolve_alias(instruction.type)];
                        const auto bits = type.layout->pointer_sized
                            ? 64U
                            : static_cast<unsigned>(*type.layout->scalar_bits);
                        if (!instruction.integer_value.has_value()) {
                            diagnose(function.id, block.id, instruction.span,
                                "integer literal is missing its parsed value");
                            continue;
                        }
                        const auto &value = *instruction.integer_value;
                        const bool valid = *type.layout->scalar_signed ? value.fits_signed(bits)
                                                                       : value.fits_unsigned(bits);
                        if (!valid)
                            diagnose(function.id, block.id, instruction.span,
                                "integer constant is out of range for `"
                                    + program.types.display(instruction.type) + "`");
                    }
                }
                if (instruction.opcode == MirOpcode::Print && instruction.print_type.has_value()
                    && *instruction.print_type < program.types.records.size()) {
                    const auto actual = !instruction.slots.empty()
                        ? slot_type(instruction.slots.front())
                        : !instruction.operands.empty() ? value_type(instruction.operands.front())
                                                        : std::nullopt;
                    if (actual.has_value() && !types.equivalent(*actual, *instruction.print_type)
                        && !has_open_type(*actual) && !has_open_type(*instruction.print_type)) {
                        diagnose(function.id, block.id, instruction.span,
                            "MIR print source type does not match its format type");
                    }
                }
                if (instruction.destination.has_value()) {
                    const auto destination_type = slot_type(*instruction.destination);
                    if (destination_type.has_value()
                        && (instruction.opcode == MirOpcode::Initialize
                            || instruction.opcode == MirOpcode::Assign)
                        && *destination_type != instruction.type
                        && !has_open_type(*destination_type) && !has_open_type(instruction.type)) {
                        diagnose(function.id, block.id, instruction.span,
                            "MIR write destination type does not match instruction type");
                    }
                }
                if (instruction.opcode == MirOpcode::Convert && instruction.operands.size() == 1) {
                    const auto source = value_type(instruction.operands.front());
                    const auto target = types.integer_type(instruction.type);
                    if (source && target && (!target->pointer_sized || target->is_signed)
                        && types.records[types.resolve_alias(*source)].kind
                            == HIRType::Kind::Pointer)
                        diagnose(function.id, block.id, instruction.span,
                            "MIR pointer address conversion requires a usize result");
                }
                if (instruction.opcode == MirOpcode::Binary && instruction.operands.size() == 2
                    && (instruction.scalar_operator == ScalarOperator::Add
                        || instruction.scalar_operator == ScalarOperator::Subtract)) {
                    const auto left = value_type(instruction.operands[0]);
                    if (left
                        && types.records[types.resolve_alias(*left)].kind
                            == HIRType::Kind::Pointer) {
                        validate_value_type(function.id, block.id, instruction.span,
                            instruction.operands[0], instruction.type, "pointer offset base");
                        const auto count = value_type(instruction.operands[1]);
                        if (count && !has_open_type(*count) && !is_integer(*count))
                            diagnose(function.id, block.id, instruction.span,
                                "MIR pointer offset requires an integer count");
                        const auto &pointer = types.records[types.resolve_alias(*left)];
                        if (pointer.arguments.size() != 1
                            || types.incomplete(pointer.arguments.front().type_id()))
                            diagnose(function.id, block.id, instruction.span,
                                "MIR pointer offset requires a complete pointee");
                    }
                }
                if (instruction.opcode == MirOpcode::ArrayToSlice) {
                    const auto source = value_type(instruction.operands.front());
                    if (source && !types.implicitly_convertible(*source, instruction.type))
                        diagnose(function.id, block.id, instruction.span,
                            "MIR array-to-slice conversion has incompatible types");
                }
                if (instruction.opcode == MirOpcode::SliceRange) {
                    const auto &slice = types.records[types.resolve_alias(instruction.type)];
                    if (!has_open_type(instruction.type) && slice.kind != HIRType::Kind::Slice)
                        diagnose(function.id, block.id, instruction.span,
                            "MIR slice range requires a slice result type");
                    validate_value_type(function.id, block.id, instruction.span,
                        instruction.operands.front(), instruction.type, "slice range source");
                    for (std::size_t i = 1; i < instruction.operands.size(); ++i) {
                        const auto bound = value_type(instruction.operands[i]);
                        if (bound && !has_open_type(*bound) && !is_integer(*bound))
                            diagnose(function.id, block.id, instruction.span,
                                "MIR slice range bound requires an integer type");
                    }
                }
                if (instruction.opcode == MirOpcode::SliceConstruct) {
                    const auto &slice
                        = program.types.records[types.resolve_alias(instruction.type)];
                    const auto pointer_id = value_type(instruction.operands[0]);
                    const auto length_id = value_type(instruction.operands[1]);
                    const auto *pointer = pointer_id.has_value()
                        ? &program.types.records[types.resolve_alias(*pointer_id)]
                        : nullptr;
                    if (slice.kind != HIRType::Kind::Slice || slice.arguments.size() != 1)
                        diagnose(function.id, block.id, instruction.span,
                            "MIR slice construction requires a slice result type");
                    else if (pointer != nullptr
                        && (pointer->kind != HIRType::Kind::Pointer
                            || pointer->arguments.size() != 1
                            || (pointer->read_only && !slice.read_only)
                            || (!types.equivalent(pointer->arguments.front().type_id(),
                                    slice.arguments.front().type_id())
                                && !has_open_type(pointer->arguments.front().type_id())
                                && !has_open_type(slice.arguments.front().type_id()))))
                        diagnose(function.id, block.id, instruction.span,
                            "MIR slice construction requires a pointer to its element type");
                    if (length_id.has_value()) {
                        const auto &length = program.types.records[types.resolve_alias(*length_id)];
                        if ((!has_open_type(*length_id)
                                && (length.kind != HIRType::Kind::Named
                                    || !length.layout.has_value() || !length.layout->pointer_sized
                                    || length.layout->scalar_signed != false
                                    || length.layout->scalar_boolean)))
                            diagnose(function.id, block.id, instruction.span,
                                "MIR slice construction length must have type `usize`");
                    }
                }
                if (instruction.opcode == MirOpcode::ConstructTuple) {
                    const auto &tuple
                        = program.types.records[types.resolve_alias(instruction.type)];
                    if (tuple.kind != HIRType::Kind::Tuple
                        || tuple.arguments.size() != instruction.operands.size())
                        diagnose(function.id, block.id, instruction.span,
                            "MIR tuple construction has an invalid type or arity");
                    else
                        for (std::size_t i = 0; i < tuple.arguments.size(); ++i)
                            validate_value_type(function.id, block.id, instruction.span,
                                instruction.operands[i], tuple.arguments[i].type_id(),
                                "tuple component");
                }
                if (instruction.opcode == MirOpcode::ConstructArray) {
                    const auto &array
                        = program.types.records[types.resolve_alias(instruction.type)];
                    if (array.kind != HIRType::Kind::Array || array.arguments.size() != 1
                        || !array.array_length) {
                        diagnose(function.id, block.id, instruction.span,
                            "MIR array construction requires an array type");
                    } else {
                        if (const auto length = concrete_integer(*array.array_length); length
                            && *length
                                != BigInt(static_cast<std::int64_t>(instruction.operands.size())))
                            diagnose(function.id, block.id, instruction.span,
                                "MIR array construction has the wrong element count");
                        for (const auto operand : instruction.operands)
                            validate_value_type(function.id, block.id, instruction.span, operand,
                                array.arguments.front().type_id(), "array element");
                    }
                }
                if (instruction.opcode == MirOpcode::ConstructStruct) {
                    const auto &type = program.types.records[representation(instruction.type)];
                    if (!type.is_record()
                        || (type.layout.has_value()
                            && (type.layout->scalar_bits.has_value()
                                || type.layout->pointer_sized))) {
                        diagnose(function.id, block.id, instruction.span,
                            "MIR structure construction requires a structure type");
                        continue;
                    }
                    const auto &fields
                        = program.types.records[representation(instruction.type)].fields;
                    if (instruction.members.size() != fields.size())
                        diagnose(function.id, block.id, instruction.span,
                            "MIR structure construction is incomplete");
                    std::unordered_set<DeclarationId> initialized_members;
                    for (const auto member : instruction.members)
                        if (!initialized_members.insert(member).second
                            || std::ranges::none_of(fields,
                                [&](const HIRField &field) { return field.declaration == member; }))
                            diagnose(function.id, block.id, instruction.span,
                                "MIR structure construction has an unknown or duplicate field");
                    if (instruction.members.size() == instruction.operands.size()) {
                        for (std::size_t index = 0; index < instruction.members.size(); ++index) {
                            const auto field = std::find_if(
                                fields.begin(), fields.end(), [&](const HIRField &candidate) {
                                    return candidate.declaration == instruction.members[index];
                                });
                            if (field != fields.end()) {
                                validate_value_type(function.id, block.id, instruction.span,
                                    instruction.operands[index], field->type,
                                    "structure field operand");
                            }
                        }
                    }
                }
                if (instruction.opcode == MirOpcode::ConstructEnum) {
                    const auto &type = program.types.records[instruction.type];
                    const auto variant = std::find_if(type.variants.begin(), type.variants.end(),
                        [&](const HIRVariant &candidate) {
                            return instruction.variant == candidate.declaration;
                        });
                    if (variant == type.variants.end()
                        || instruction.operands.size() != (variant->payload.has_value() ? 1U : 0U))
                        diagnose(function.id, block.id, instruction.span,
                            "MIR enum construction has an invalid variant or payload count");
                    else if (variant->payload.has_value())
                        validate_value_type(function.id, block.id, instruction.span,
                            instruction.operands.front(), *variant->payload, "enum payload");
                }
                if (instruction.opcode == MirOpcode::Read && instruction.variant.has_value()
                    && instruction.slots.size() == 1) {
                    const auto source = function.slots[instruction.slots.front()].type;
                    const auto &type = program.types.records[representation(source)];
                    const auto variant = std::find_if(type.variants.begin(), type.variants.end(),
                        [&](const HIRVariant &candidate) {
                            return instruction.variant == candidate.declaration;
                        });
                    if (variant == type.variants.end() || !variant->payload.has_value()
                        || !types.equivalent(*variant->payload, instruction.type))
                        diagnose(function.id, block.id, instruction.span,
                            "MIR payload read has an invalid variant or type");
                    if (!instruction.operands.empty())
                        validate_value_type(function.id, block.id, instruction.span,
                            instruction.operands.front(), source, "payload source");
                }
                if (instruction.opcode == MirOpcode::Read && !instruction.variant.has_value()
                    && !instruction.slots.empty()
                    && !types.equivalent(
                        instruction.type, function.slots[instruction.slots.front()].type)
                    && !has_open_type(instruction.type)
                    && !has_open_type(function.slots[instruction.slots.front()].type))
                    diagnose(function.id, block.id, instruction.span,
                        "MIR read type does not match its slot");
                if (instruction.opcode == MirOpcode::AddressOf && !instruction.slots.empty()) {
                    const auto &pointer
                        = program.types.records[types.resolve_alias(instruction.type)];
                    if (pointer.kind != HIRType::Kind::Pointer || pointer.arguments.size() != 1
                        || (function.slots[instruction.slots.front()].read_only
                            && !pointer.read_only)
                        || !types.equivalent(pointer.arguments.front().type_id(),
                            function.slots[instruction.slots.front()].type))
                        diagnose(function.id, block.id, instruction.span,
                            "MIR address result has an incompatible pointee type");
                }
                if ((instruction.opcode == MirOpcode::Initialize
                        || instruction.opcode == MirOpcode::Assign)
                    && !instruction.operands.empty() && instruction.destination.has_value()) {
                    const auto destination_type = slot_type(*instruction.destination);
                    if (destination_type.has_value()) {
                        const auto &destination = function.slots[*instruction.destination];
                        const bool immutable_initialization
                            = instruction.opcode == MirOpcode::Initialize
                            && destination.projections.empty()
                            && (destination.root_kind == LocationRootKind::Local
                                || destination.root_kind == LocationRootKind::Global);
                        if (destination.read_only && !immutable_initialization)
                            diagnose(function.id, block.id, instruction.span,
                                "MIR write targets a read-only location");
                        validate_value_type(function.id, block.id, instruction.span,
                            instruction.operands.back(), *destination_type, "assignment operand");
                    }
                }
                if (instruction.opcode == MirOpcode::FunctionAddress) {
                    const auto *callee
                        = instruction.callee ? lookup_function(*instruction.callee) : nullptr;
                    const auto &signature = types.records[types.resolve_alias(instruction.type)];
                    if (callee == nullptr
                        || (!callee->closure && !callee->external_c_abi && !callee->export_symbol)
                        || (signature.kind != HIRType::Kind::CFunction
                            && signature.kind != HIRType::Kind::Function)
                        || signature.arguments.empty()) {
                        diagnose(function.id, block.id, instruction.span,
                            "MIR function address requires a native function and C pointer type");
                    } else {
                        if (signature.c_variadic != callee->c_variadic
                            || signature.arguments.size() != callee->parameter_slots.size() + 1
                            || !types.equivalent(signature.arguments.front().type_id(),
                                callee->logical_return_type.value_or(callee->return_type)))
                            diagnose(function.id, block.id, instruction.span,
                                "MIR function address signature mismatch");
                        for (std::size_t index = 0; index < callee->parameter_slots.size()
                            && index + 1 < signature.arguments.size();
                            ++index)
                            if (!types.equivalent(signature.arguments[index + 1].type_id(),
                                    callee->slots[callee->parameter_slots[index]].type))
                                diagnose(function.id, block.id, instruction.span,
                                    "MIR function address parameter mismatch");
                    }
                }
                if (instruction.opcode == MirOpcode::IndirectCall) {
                    const auto target = instruction.operands.empty()
                        ? std::nullopt
                        : value_type(instruction.operands.front());
                    if (!target
                        || (types.records[types.resolve_alias(*target)].kind
                                != HIRType::Kind::CFunction
                            && types.records[types.resolve_alias(*target)].kind
                                != HIRType::Kind::Function)
                        || types.records[types.resolve_alias(*target)].arguments.empty()) {
                        diagnose(function.id, block.id, instruction.span,
                            "MIR indirect call requires a C function pointer");
                    } else {
                        const auto &signature = types.records[types.resolve_alias(*target)];
                        auto expected_return = signature.arguments.front().type_id();
                        if (signature.kind == HIRType::Kind::Function)
                            if (const auto result = program.error_result_for(expected_return))
                                expected_return = *result;
                        if (instruction.operands.size() < signature.arguments.size()
                            || (!signature.c_variadic
                                && instruction.operands.size() != signature.arguments.size())
                            || !types.equivalent(instruction.type, expected_return))
                            diagnose(function.id, block.id, instruction.span,
                                "MIR indirect call signature mismatch");
                        for (std::size_t index = 1; index < signature.arguments.size()
                            && index < instruction.operands.size();
                            ++index)
                            validate_value_type(function.id, block.id, instruction.span,
                                instruction.operands[index], signature.arguments[index].type_id(),
                                "C indirect argument");
                    }
                }
                if (instruction.opcode == MirOpcode::Call && instruction.callee.has_value()) {
                    if (const auto *callee = lookup_function(*instruction.callee)) {
                        if (instruction.generic_arguments.size()
                            != callee->generic_parameters.size())
                            diagnose(function.id, block.id, instruction.span,
                                "MIR call has an incomplete generic argument list");
                        for (std::size_t index = 0; index < instruction.operands.size()
                            && index < callee->parameter_slots.size();
                            ++index) {
                            const auto parameter_type
                                = callee->parameter_slots[index] < callee->slots.size()
                                ? std::optional<TypeId> { callee
                                          ->slots[callee->parameter_slots[index]]
                                          .type }
                                : std::nullopt;
                            if (parameter_type.has_value()) {
                                const auto expected = callee->generic_parameters.empty()
                                    ? *parameter_type
                                    : substitute_generic(
                                          *parameter_type, *callee, instruction.generic_arguments);
                                const auto actual = value_type(instruction.operands[index]);
                                const bool matches = actual.has_value()
                                    && equivalent_under_constraints(
                                        *actual, expected, equivalent_under_constraints);
                                if (actual.has_value() && !matches) {
                                    diagnose(function.id, block.id, instruction.span,
                                        "MIR call argument type does not match instantiated callee "
                                        "`" + callee->name
                                            + "` parameter " + std::to_string(index) + " (actual `"
                                            + types.display(*actual) + "`, expected `"
                                            + types.display(expected) + "`, type arguments "
                                            + std::to_string(instruction.generic_arguments.size())
                                            + ")");
                                }
                            }
                        }
                        const auto expected_return = callee->generic_parameters.empty()
                            ? callee->return_type
                            : substitute_generic(
                                  callee->return_type, *callee, instruction.generic_arguments);
                        const bool return_matches = equivalent_under_constraints(
                            instruction.type, expected_return, equivalent_under_constraints);
                        if (!return_matches) {
                            diagnose(function.id, block.id, instruction.span,
                                "MIR call result type does not match its callee");
                        }
                    }
                }
            }
        }

        for (const auto &block : function.blocks) {
            if (!block.terminator.has_value()) {
                continue;
            }
            const auto &terminator = *block.terminator;
            if (terminator.kind == MirTerminatorKind::Unwind && !function.unwind_entry)
                diagnose(
                    function.id, block.id, terminator.span, "MIR Unwind requires cleanup state");
            for (const auto operand : terminator.operands) {
                if (!value_definitions.contains(operand)) {
                    diagnose(function.id, block.id, terminator.span,
                        "MIR terminator uses an undefined value");
                }
            }
            switch (terminator.kind) {
            case MirTerminatorKind::Branch:
                if (!terminator.operands.empty()) {
                    diagnose(function.id, block.id, terminator.span,
                        "MIR branch cannot have value operands");
                }
                break;
            case MirTerminatorKind::ConditionalBranch:
                if (terminator.operands.size() != 1) {
                    diagnose(function.id, block.id, terminator.span,
                        "conditional MIR branch must have one condition operand");
                } else if (const auto type = value_type(terminator.operands.front());
                    type && !is_boolean(*type) && !has_open_type(*type)) {
                    diagnose(function.id, block.id, terminator.span,
                        "conditional MIR branch condition has an invalid type");
                }
                break;
            case MirTerminatorKind::Switch:
                if (terminator.operands.size() != 1) {
                    diagnose(function.id, block.id, terminator.span,
                        "MIR switch must have one scrutinee operand");
                }
                break;
            case MirTerminatorKind::Return: {
                const auto return_type = function.return_type;
                if (terminator.operands.size() > 1) {
                    diagnose(function.id, block.id, terminator.span,
                        "MIR return must have at most one operand");
                }
                if (return_type < program.types.records.size()
                    && !is_unit_type(program.types.records[return_type])) {
                    if (terminator.operands.empty()) {
                        if (!has_open_type(return_type))
                            diagnose(function.id, block.id, terminator.span,
                                "MIR return is missing a value");
                    } else {
                        validate_value_type(function.id, block.id, terminator.span,
                            terminator.operands.front(), return_type, "return operand");
                    }
                } else if (!terminator.operands.empty()) {
                    validate_value_type(function.id, block.id, terminator.span,
                        terminator.operands.front(), return_type, "unit return operand");
                }
                break;
            }
            case MirTerminatorKind::Unwind:
            case MirTerminatorKind::Panic:
            case MirTerminatorKind::Abort:
            case MirTerminatorKind::Unreachable:
                if (!terminator.operands.empty()) {
                    diagnose(function.id, block.id, terminator.span,
                        "terminal MIR operation cannot have value operands");
                }
                break;
            }
            for (const auto &edge : terminator.successors) {
                if (!edge_ids.insert(edge.id).second) {
                    diagnose(function.id, block.id, edge.span, "duplicate MIR edge identifier");
                }
                if (const auto found = block_indices.find(edge.target);
                    found == block_indices.end()) {
                    diagnose(function.id, block.id, edge.span, "MIR edge targets an unknown block");
                } else {
                    predecessors[edge.target].push_back(block.id);
                    const auto *target = &function.blocks[found->second];
                    if (edge.arguments.size() != target->parameters.size()) {
                        diagnose(function.id, block.id, edge.span,
                            "MIR edge argument count does not match block parameters");
                    } else {
                        for (std::size_t argument = 0; argument < edge.arguments.size();
                            ++argument) {
                            const auto type = value_type(edge.arguments[argument]);
                            if (type && *type != target->parameters[argument].type) {
                                diagnose(function.id, block.id, edge.span,
                                    "MIR edge argument type does not match its block parameter");
                            }
                        }
                    }
                }
            }

            const bool terminal = terminator.kind == MirTerminatorKind::Unwind
                || terminator.kind == MirTerminatorKind::Return
                || terminator.kind == MirTerminatorKind::Abort
                || terminator.kind == MirTerminatorKind::Unreachable;
            if (terminal && !terminator.successors.empty()) {
                diagnose(function.id, block.id, terminator.span,
                    "terminal MIR instruction has successors");
            }
            if (!terminal && terminator.kind != MirTerminatorKind::Panic
                && terminator.successors.empty()) {
                diagnose(function.id, block.id, terminator.span,
                    "nonterminal MIR instruction has no successor");
            }
            if (terminator.kind == MirTerminatorKind::ConditionalBranch
                && terminator.successors.size() != 2) {
                diagnose(function.id, block.id, terminator.span,
                    "conditional MIR branch must have two successors");
            } else if (terminator.kind == MirTerminatorKind::ConditionalBranch
                && (terminator.successors[0].kind != MirEdgeKind::True
                    || terminator.successors[1].kind != MirEdgeKind::False)) {
                diagnose(function.id, block.id, terminator.span,
                    "conditional MIR branch edges must be True then False");
            }
            if (terminator.kind == MirTerminatorKind::Branch && terminator.successors.size() != 1) {
                diagnose(
                    function.id, block.id, terminator.span, "MIR branch must have one successor");
            }
            if (terminator.kind == MirTerminatorKind::Branch && terminator.successors.size() == 1
                && (terminator.successors.front().kind == MirEdgeKind::True
                    || terminator.successors.front().kind == MirEdgeKind::False
                    || terminator.successors.front().kind == MirEdgeKind::Variant)) {
                diagnose(function.id, block.id, terminator.span,
                    "unconditional MIR branch has an invalid edge kind");
            }
            if (terminator.kind == MirTerminatorKind::Switch && terminator.successors.empty()) {
                diagnose(function.id, block.id, terminator.span,
                    "MIR switch must have at least one successor");
            }
            if (terminator.kind == MirTerminatorKind::Switch) {
                const auto scrutinee = terminator.operands.size() == 1
                    ? value_type(terminator.operands.front())
                    : std::nullopt;
                std::unordered_set<DeclarationId> expected;
                if (scrutinee.has_value())
                    for (const auto &variant :
                        program.types.records[representation(*scrutinee)].variants)
                        expected.insert(variant.declaration);
                std::unordered_set<DeclarationId> variants;
                for (const auto &edge : terminator.successors) {
                    if (edge.kind != MirEdgeKind::Variant || !edge.variant.has_value()
                        || !variants.insert(*edge.variant).second) {
                        diagnose(function.id, block.id, edge.span,
                            "MIR switch has an invalid or duplicate variant edge");
                    }
                }
                if (expected.empty() || expected != variants)
                    diagnose(function.id, block.id, terminator.span,
                        "MIR switch variants do not match its scrutinee type");
            }
            if ((terminator.kind == MirTerminatorKind::Unwind
                    || terminator.kind == MirTerminatorKind::Panic
                    || terminator.kind == MirTerminatorKind::Return
                    || terminator.kind == MirTerminatorKind::Abort
                    || terminator.kind == MirTerminatorKind::Unreachable)
                && !terminator.successors.empty()) {
                diagnose(function.id, block.id, terminator.span,
                    "terminal MIR operation cannot have successors");
            }
        }

        // Data-flow analysis requires the structural identities checked above.
        if (!result.valid())
            return result;
        const MirControlFlow flow(function);
        const auto &reachable = flow.reachable;
        // Compiler-created temporaries must be initialized before their addresses
        // are exposed. Source locals may be read while uninitialized in default
        // mode; that is source-level undefined behavior, not a MIR structural error.
        // Slot IDs are dense after structural verification. Word-sized sets
        // avoid allocating a hash entry for every slot in every CFG block.
        using SlotSet = std::vector<std::uint64_t>;
        const auto words = (function.slots.size() + 63) / 64;
        const auto contains = [](const SlotSet &state, SlotId id) {
            return (state[id / 64] & (std::uint64_t { 1 } << (id % 64))) != 0;
        };
        const auto insert
            = [](SlotSet &state, SlotId id) { state[id / 64] |= std::uint64_t { 1 } << (id % 64); };
        SlotSet owned_roots(words);
        for (const auto &slot : function.slots)
            if (slot.root_kind != LocationRootKind::Indirect
                && slot.root_kind != LocationRootKind::Global && slot.projections.empty())
                insert(owned_roots, slot.id);
        SlotSet initialized_parameters(words);
        for (const auto slot : function.parameter_slots)
            insert(initialized_parameters, slot);
        std::vector<SlotSet> initialized_in(function.blocks.size(), owned_roots);
        std::vector<SlotSet> initialized_out(function.blocks.size(), owned_roots);
        std::vector<SlotSet> writes(function.blocks.size(), SlotSet(words));
        for (std::size_t index = 0; index < function.blocks.size(); ++index)
            for (const auto &instruction : function.blocks[index].instructions)
                if (instruction.destination && contains(owned_roots, *instruction.destination))
                    insert(writes[index], *instruction.destination);
        bool initialization_changed = true;
        while (initialization_changed) {
            initialization_changed = false;
            for (std::size_t index = 0; index < function.blocks.size(); ++index) {
                const auto &block = function.blocks[index];
                if (!reachable.contains(block.id))
                    continue;
                auto incoming = block.id == 0 ? initialized_parameters : owned_roots;
                if (block.id != 0)
                    for (const auto predecessor : flow.predecessors.at(block.id)) {
                        if (!reachable.contains(predecessor))
                            continue;
                        const auto &state = initialized_out[block_indices.at(predecessor)];
                        for (std::size_t word = 0; word < words; ++word)
                            incoming[word] &= state[word];
                    }
                auto outgoing = incoming;
                for (std::size_t word = 0; word < words; ++word)
                    outgoing[word] |= writes[index][word];
                if (incoming != initialized_in[index] || outgoing != initialized_out[index]) {
                    initialized_in[index] = std::move(incoming);
                    initialized_out[index] = std::move(outgoing);
                    initialization_changed = true;
                }
            }
        }
        for (std::size_t index = 0; index < function.blocks.size(); ++index) {
            const auto &block = function.blocks[index];
            if (!reachable.contains(block.id))
                continue;
            auto state = initialized_in[index];
            for (const auto &instruction : block.instructions) {
                if (instruction.opcode == MirOpcode::AddressOf) {
                    const auto require_initialized = [&](SlotId id) {
                        const auto *root = root_slot(function.slots[id]);
                        if (root && root->root_kind == LocationRootKind::Temporary
                            && !contains(state, root->id))
                            diagnose(function.id, block.id, instruction.span,
                                "MIR reads storage before definite initialization");
                    };
                    for (const auto slot : instruction.slots)
                        require_initialized(slot);
                    if (instruction.destination)
                        require_initialized(*instruction.destination);
                }
                if (instruction.destination && contains(owned_roots, *instruction.destination))
                    insert(state, *instruction.destination);
            }
        }
        const auto check_use = [&](ValueId value, BlockId use_block, std::size_t use_index,
                                   SourceSpan span) {
            const auto definition = value_definitions.find(value);
            if (definition == value_definitions.end()) {
                diagnose(function.id, use_block, span, "MIR instruction uses an undefined value");
                return;
            }
            const auto def_block = definition->second.block;
            const auto def_index = definition->second.index;
            if (def_block == use_block) {
                if (def_index != std::numeric_limits<std::size_t>::max() && def_index >= use_index)
                    diagnose(
                        function.id, use_block, span, "MIR value is used before its definition");
            } else {
                const auto index = block_indices.find(use_block);
                if (index == block_indices.end() || !flow.dominates(def_block, use_block)) {
                    diagnose(function.id, use_block, span,
                        "MIR value definition does not dominate its use");
                }
            }
        };
        for (const auto &block : function.blocks) {
            for (std::size_t i = 0; i < block.instructions.size(); ++i) {
                const auto &instruction = block.instructions[i];
                for (const auto operand : instruction.operands) {
                    if (instruction.opcode == MirOpcode::HandleEnd && i == 0) {
                        // The normal result is consumed only on ordinary incoming edges.
                        for (const auto predecessor : predecessors[block.id]) {
                            const auto *source = block_by_id(function, predecessor);
                            check_use(operand, predecessor, source->instructions.size(),
                                instruction.span);
                        }
                    } else {
                        check_use(operand, block.id, i, instruction.span);
                    }
                }
                const auto check_slot = [&](SlotId id) {
                    if (id >= function.slots.size())
                        return;
                    const auto &slot = function.slots[id];
                    auto scope = std::optional<ScopeId> { instruction.scope };
                    while (scope.has_value() && *scope != slot.scope)
                        scope = function.scopes[*scope].parent;
                    if (!scope.has_value())
                        diagnose(function.id, block.id, instruction.span,
                            "MIR slot is used outside its lexical scope");
                    if (slot.pointer_value.has_value())
                        check_use(*slot.pointer_value, block.id, i, instruction.span);
                    for (const auto &projection : slot.projections)
                        if (projection.index.has_value())
                            check_use(*projection.index, block.id, i, instruction.span);
                };
                for (const auto slot : instruction.slots)
                    check_slot(slot);
                if (instruction.destination.has_value())
                    check_slot(*instruction.destination);
                if (instruction.interface_call) {
                    const auto &requirement = *instruction.interface_call;
                    const auto valid_type
                        = [&](TypeId id) { return id < program.types.records.size(); };
                    if (instruction.opcode != MirOpcode::Call || instruction.callee
                        || !requirement.valid_dispatch(program.types)
                        || !valid_type(requirement.return_type)
                        || instruction.operands.size() != requirement.parameter_types.size())
                        diagnose(function.id, block.id, instruction.span,
                            "MIR interface call has an invalid requirement");
                    else {
                        if (!equivalent_under_constraints(instruction.type, requirement.return_type,
                                equivalent_under_constraints))
                            diagnose(function.id, block.id, instruction.span,
                                "MIR interface call has an invalid owner or result");
                        for (std::size_t p = 0; p < requirement.parameter_types.size(); ++p) {
                            const auto actual = value_type(instruction.operands[p]);
                            if (!valid_type(requirement.parameter_types[p]) || !actual
                                || !equivalent_under_constraints(*actual,
                                    requirement.parameter_types[p], equivalent_under_constraints))
                                diagnose(function.id, block.id, instruction.span,
                                    "MIR interface call operand type does not match its "
                                    "requirement");
                        }
                        for (const auto effect : requirement.uses_bounds)
                            if (!valid_type(effect))
                                diagnose(function.id, block.id, instruction.span,
                                    "MIR interface call has an invalid uses bound");
                    }
                }
                if (instruction.opcode == MirOpcode::Call && !instruction.callee.has_value()
                    && !instruction.interface_call)
                    diagnose(
                        function.id, block.id, instruction.span, "MIR call has no resolved target");
                if (instruction.callee.has_value() && !functions.contains(*instruction.callee)) {
                    diagnose(function.id, block.id, instruction.span,
                        "MIR call refers to an unknown function");
                }
                if (instruction.opcode == MirOpcode::Call && instruction.callee.has_value()) {
                    if (const auto *callee = lookup_function(*instruction.callee); callee
                        && (instruction.operands.size() < callee->parameter_slots.size()
                            || (!callee->c_variadic
                                && instruction.operands.size()
                                    != callee->parameter_slots.size()))) {
                        diagnose(function.id, block.id, instruction.span,
                            "MIR call argument count does not match its callee");
                    }
                }
            }
            if (block.terminator.has_value()) {
                const auto index = block.instructions.size();
                for (const auto operand : block.terminator->operands) {
                    check_use(operand, block.id, index, block.terminator->span);
                }
            }
        }
        for (const auto &block : function.blocks) {
            if (!block.terminator.has_value())
                continue;
            for (const auto &edge : block.terminator->successors) {
                for (const auto value : edge.arguments) {
                    check_use(value, block.id, block.instructions.size(), edge.span);
                }
            }
        }
    }
    return result;
}

MirVerificationResult verify_mir_analysis(
    const MirProgram &program, bool concrete, bool continuations_prepared)
{
    MirVerificationResult result;
    std::unordered_map<FunctionId, const MirFunction *> functions;
    for (const auto &function : program.functions)
        functions.emplace(function.id, &function);
    const auto diagnose = [&](FunctionId function, std::string message, SourceSpan span = { }) {
        result.diagnostics.emplace_back(function, std::nullopt, span, std::move(message));
    };
    // All functions in this pass share one immutable concrete type graph.
    std::vector<bool> visited(concrete ? program.types.records.size() : 0);
    for (const auto &function : program.functions) {
        std::unordered_set<BlockId> block_ids;
        std::unordered_map<EdgeId, std::pair<BlockId, BlockId>> edges;
        for (const auto &block : function.blocks) {
            block_ids.insert(block.id);
            if (!block.terminator.has_value())
                continue;
            for (const auto &edge : block.terminator->successors) {
                if (!edges.emplace(edge.id, std::pair { block.id, edge.target }).second) {
                    diagnose(function.id, "CFG contains a duplicate edge identifier");
                }
            }
        }
        std::unordered_map<ValueId, TypeId> values;
        std::unordered_map<NodeId, const MirBlock *> instruction_blocks;
        for (const auto &block : function.blocks) {
            for (const auto &parameter : block.parameters)
                values.emplace(parameter.value, parameter.type);
            for (const auto &instruction : block.instructions) {
                instruction_blocks.emplace(instruction.id, &block);
                if (instruction.result.has_value())
                    values.emplace(*instruction.result, instruction.type);
            }
        }
        std::unordered_set<NodeId> suspension_points;
        std::unordered_map<NodeId, std::vector<TypeId>> expected_suspensions;
        if (continuations_prepared) {
            for (const auto &block : function.blocks) {
                for (const auto &instruction : block.instructions) {
                    if (instruction.opcode == MirOpcode::IndirectCall
                        && !instruction.operands.empty()) {
                        const auto &type = program.types.records[program.types.resolve_alias(
                            values.at(instruction.operands.front()))];
                        if (auto effects = suspending_effects(program.types, type);
                            !effects.empty())
                            expected_suspensions.emplace(instruction.id, std::move(effects));
                    } else if (instruction.opcode == MirOpcode::Perform) {
                        auto &effects = expected_suspensions[instruction.id];
                        if (instruction.effect_type.has_value())
                            effects.push_back(*instruction.effect_type);
                    } else if (instruction.opcode == MirOpcode::Resume
                        || (instruction.opcode == MirOpcode::HandleEnd
                            && function.has_continuation)) {
                        expected_suspensions.emplace(instruction.id, std::vector<TypeId> { });
                    } else if (instruction.opcode == MirOpcode::Call
                        && instruction.callee.has_value()) {
                        const auto callee = functions.find(*instruction.callee);
                        if (callee != functions.end() && callee->second->has_continuation
                            && has_suspending_effects(program.types, callee->second->effect_bounds))
                            expected_suspensions.emplace(
                                instruction.id, callee->second->effect_bounds);
                    }
                }
            }
            if (function.has_continuation != !expected_suspensions.empty())
                diagnose(function.id, "MIR continuation flag does not match its operations");
        }
        for (const auto &point : function.continuation_points) {
            if (continuations_prepared) {
                const auto expected = expected_suspensions.find(point.instruction);
                if (expected == expected_suspensions.end() || expected->second != point.effects)
                    diagnose(function.id, "MIR continuation has an invalid operation or effects");
            }
            const auto instruction = instruction_blocks.find(point.instruction);
            if (!function.has_continuation || !suspension_points.insert(point.instruction).second
                || instruction == instruction_blocks.end()
                || !block_ids.contains(point.resume_block)) {
                diagnose(function.id, "MIR continuation has an invalid suspension or resume point");
                continue;
            }
            const auto &block = *instruction->second;
            if (block.instructions.empty() || block.instructions.back().id != point.instruction
                || !block.terminator.has_value()
                || block.terminator->kind != MirTerminatorKind::Branch
                || block.terminator->successors.size() != 1
                || block.terminator->successors.front().target != point.resume_block)
                diagnose(function.id, "MIR continuation does not follow its suspension");
            if (point.live_values.size() != point.frame_types.size()
                || point.live_slots.size() != point.slot_types.size()) {
                diagnose(function.id, "MIR continuation frame types do not match its live storage");
                continue;
            }
            std::unordered_set<ValueId> live_values;
            for (std::size_t i = 0; i < point.live_values.size(); ++i) {
                const auto found = values.find(point.live_values[i]);
                if (!live_values.insert(point.live_values[i]).second || found == values.end()
                    || found->second != point.frame_types[i]
                    || (!block.instructions.empty()
                        && block.instructions.back().result == point.live_values[i]))
                    diagnose(function.id, "MIR continuation has an invalid live value type");
            }
            std::unordered_set<SlotId> live_slots;
            for (std::size_t i = 0; i < point.live_slots.size(); ++i) {
                const auto slot = point.live_slots[i];
                if (!live_slots.insert(slot).second || slot >= function.slots.size()
                    || function.slots[slot].type != point.slot_types[i])
                    diagnose(function.id, "MIR continuation has an invalid live slot type");
            }
            for (const auto effect : point.effects)
                if (effect >= program.types.records.size())
                    diagnose(function.id, "MIR continuation has an unknown effect");
        }
        if (continuations_prepared)
            for (const auto &[instruction, effects] : expected_suspensions) {
                (void)effects;
                if (!suspension_points.contains(instruction))
                    diagnose(function.id, "MIR suspension is missing its continuation point");
            }
        for (const auto &fact : function.pointer_facts) {
            const auto value = values.find(fact.value);
            if (value == values.end() || value->second >= program.types.records.size()
                || program.types.records[value->second].kind != HIRType::Kind::Pointer
                || (fact.target.has_value() && *fact.target >= function.slots.size())
                || (fact.proven && !fact.target.has_value()))
                diagnose(function.id, "MIR pointer fact has no valid value or proven target");
        }
        if (concrete) {
            const auto validate = [&](TypeId id, const auto &self) -> void {
                if (id >= visited.size() || visited[id])
                    return;
                visited[id] = true;
                const auto &type = program.types.records[id];
                if (type.parameter || type.kind == HIRType::Kind::Inference
                    || type.kind == HIRType::Kind::Common
                    || (type.array_length && type.array_length->dependent()))
                    diagnose(function.id,
                        "concrete MIR contains an unresolved type or array length: `"
                            + program.types.display(id) + "` in `" + function.name + "`",
                        type.span);
                for (std::size_t index = 0;
                    index < std::min(type.parameters.size(), type.arguments.size()); ++index) {
                    const auto &parameter = type.parameters[index];
                    const auto &argument = type.arguments[index];
                    if ((parameter.kind == GenericParameter::Kind::Type) != argument.is_type()) {
                        diagnose(
                            function.id, "concrete generic argument has the wrong kind", type.span);
                    } else if (!argument.is_type()) {
                        const auto valid = parameter.constant_type
                            && ConstraintEvaluator::evaluate_constant(program.types,
                                { parameter.kind == GenericParameter::Kind::Boolean
                                        ? ConstraintPayload { UnaryConstantConstraint(
                                              UnaryConstantConstraint::Kind::Boolean,
                                              argument.constant()) }
                                        : ConstraintPayload { Representable(
                                              argument.constant(), *parameter.constant_type) },
                                    { } })
                                   .satisfied();
                        if (!valid)
                            diagnose(function.id,
                                "concrete generic constant argument does not satisfy its bound",
                                type.span);
                    }
                }
                if (!program.types.incomplete(id) && type.kind != HIRType::Kind::Never
                    && type.effect_declaration == 0
                    && type.declaration_kind != TypeDecl::Kind::Interface
                    && !storage_layout(program.types, id))
                    diagnose(function.id,
                        "concrete type has an invalid or overflowing storage layout", type.span);
                for (const auto &argument : type.arguments) {
                    if (argument.is_type())
                        self(argument.type_id(), self);
                    else if (!evaluate(argument.constant()))
                        diagnose(function.id,
                            "concrete type contains an unresolved constant argument", type.span);
                }
                for (const auto &field : type.fields)
                    self(field.type, self);
                for (const auto &variant : type.variants)
                    if (variant.payload)
                        self(*variant.payload, self);
                if (type.underlying)
                    self(*type.underlying, self);
            };
            validate(function.return_type, validate);
            for (const auto &slot : function.slots)
                validate(slot.type, validate);
            for (const auto &block : function.blocks)
                for (const auto &instruction : block.instructions) {
                    validate(instruction.type, validate);
                    for (const auto operand : instruction.type_operands)
                        validate(operand, validate);
                    if (instruction.interface_call)
                        diagnose(function.id,
                            "concrete MIR contains an unresolved interface requirement",
                            instruction.span);
                    if (instruction.constant
                        && std::holds_alternative<ConstantExpression>(*instruction.constant))
                        diagnose(
                            function.id, "concrete MIR contains an unresolved compile-time value");
                }
        }
        if (concrete && !function.generic_parameters.empty()) {
            diagnose(function.id, "concrete MIR contains a generic function");
        }
        if (concrete) {
            for (const auto &block : function.blocks) {
                for (const auto &instruction : block.instructions) {
                    if (instruction.opcode == MirOpcode::Call
                        && !instruction.generic_arguments.empty()) {
                        diagnose(function.id, "concrete MIR contains unresolved type arguments");
                    }
                }
            }
        }
    }
    return result;
}

} // namespace ryo::compiler
