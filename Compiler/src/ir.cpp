#include <ryo/compiler/core.hpp>
#include <ryo/compiler/ir.hpp>
#include <ryo/compiler/primitives.hpp>

#include <algorithm>
#include <limits>
#include <unordered_set>
#include <utility>

namespace ryo::compiler {

namespace {

struct SpanScope {
    SourceSpan &current;
    SourceSpan previous;
    ~SpanScope() { current = previous; }
};

class FunctionLowerer {
public:
    FunctionLowerer(const HIRProgram &program, const HIRFunction &function)
        : program_(program)
        , function_(function)
    {
        mir_.id = function_.id;
        mir_.declaration = function_.declaration;
        mir_.name = function_.name;
        mir_.has_receiver = function_.receiver.has_value();
        mir_.is_handler = function_.is_handler;
        mir_.external_symbol = function_.external_symbol;
        mir_.effect_bounds = function_.effect_bounds;
        mir_.file_index = function_.file_index;
        active_span_ = function_.span;
        mir_.blocks.push_back(MirBlock { .id = 0, .scope_depth = 0, .parameters = { } });
        mir_.blocks.front().span = function_.span;
        current_ = 0;
        scopes_.emplace_back();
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
        mir_.return_type = function_.return_type;
    }

    MirFunction lower()
    {
        if (function_.external_symbol.has_value())
            return std::move(mir_);
        lower_statements(function_.body, false);
        if (function_.is_handler) {
            for (const auto &block : mir_.blocks) {
                for (const auto &instruction : block.instructions) {
                    if (instruction.opcode == MirOpcode::Resume && instruction.result.has_value()
                        && instruction.type < program_.types.size()
                        && program_.types[instruction.type].expression.kind
                            != TypeExpr::Kind::Unit) {
                        mir_.return_type = instruction.type;
                        break;
                    }
                }
                if (mir_.return_type != function_.return_type)
                    break;
            }
        }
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
            mir_.blocks[current_].terminator = std::move(terminator);
        }
        return std::move(mir_);
    }

private:
    struct Value {
        ValueId id = 0;
        TypeId type = 0;
        HIRValueCategory category = HIRValueCategory::Value;
        std::optional<SlotId> slot;
    };

    struct LoopTargets {
        BlockId condition = 0;
        BlockId exit = 0;
    };

    struct ActiveHandler {
        TypeId effect = 0;
        std::string operation;
        FunctionId function = 0;
    };

    const HIRProgram &program_;
    const HIRFunction &function_;
    MirFunction mir_;
    BlockId current_ = 0;
    NodeId next_instruction_ = 0;
    ValueId next_value_ = 0;
    EdgeId next_edge_ = 0;
    DeclarationId next_temporary_ = std::numeric_limits<DeclarationId>::max();
    std::unordered_map<DeclarationId, SlotId> slots_by_declaration_;
    std::vector<std::vector<SlotId>> scopes_;
    std::vector<LoopTargets> loops_;
    std::vector<TypeId> handle_result_types_;
    std::vector<std::vector<ActiveHandler>> active_handlers_;
    SourceSpan active_span_;

    [[nodiscard]] const HIRDeclaration *declaration(DeclarationId id) const
    {
        const auto found = std::find_if(program_.declarations.begin(), program_.declarations.end(),
            [&](const auto &candidate) { return candidate.id == id; });
        return found == program_.declarations.end() ? nullptr : &*found;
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
            .pointer_value = std::nullopt,
            .span = active_span_ });
        return id;
    }

    SlotId temporary_slot(TypeId type)
    {
        const auto declaration = next_temporary_--;
        const auto slot = make_slot(LocationRootKind::Temporary, declaration, type);
        scopes_.back().push_back(slot);
        return slot;
    }

    SlotId project_slot(SlotId base, DeclarationId member, TypeId type,
        LocationProjection::Kind kind = LocationProjection::Kind::Field,
        std::optional<ValueId> pointer_value = std::nullopt)
    {
        const auto &base_slot = mir_.slots[base];
        auto projections = base_slot.projections;
        const auto base_pointer_value = base_slot.pointer_value;
        const auto root_kind = base_slot.root_kind;
        const auto root_declaration = base_slot.root_declaration;
        projections.push_back({ kind, member, std::nullopt });
        const auto slot = make_slot(root_kind, root_declaration, type, std::move(projections));
        mir_.slots[slot].pointer_value
            = pointer_value.has_value() ? pointer_value : base_pointer_value;
        return slot;
    }

    std::optional<SlotId> lower_slot(NodeId expression_id)
    {
        if (expression_id >= program_.expressions.size()) {
            return std::nullopt;
        }
        const auto &expression = program_.expressions[expression_id];
        if (expression.location.has_value()) {
            const auto &path = *expression.location;
            std::optional<SlotId> current;
            if (path.root.kind == HIRLocationRoot::Kind::Indirect
                && path.root.pointer_value.has_value()) {
                const auto pointer = lower_expression(*path.root.pointer_value, false);
                if (pointer.has_value()) {
                    current = project_slot(temporary_slot(pointer->type), 0, path.root_type,
                        LocationProjection::Kind::Dereference, pointer->id);
                }
            } else if (path.root.kind == HIRLocationRoot::Kind::Temporary
                && path.root.initializer.has_value()) {
                const auto initial = lower_expression(*path.root.initializer, true);
                if (!initial.has_value())
                    return std::nullopt;
                current = temporary_slot(path.root_type);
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
                        const auto index = lower_expression(*projection.index, false);
                        if (!index.has_value())
                            return std::nullopt;
                        const auto slot = project_slot(
                            *current, 0, path.result_type, LocationProjection::Kind::Index);
                        mir_.slots[slot].projections.back().index = index->id;
                        current = slot;
                        continue;
                    }
                    const auto *member = declaration(projection.declaration);
                    if (member == nullptr)
                        return std::nullopt;
                    current = project_slot(*current, member->id, member->type,
                        projection.kind == HIRLocationProjection::Kind::EnumPayload
                            ? LocationProjection::Kind::EnumPayload
                            : LocationProjection::Kind::Field);
                }
                return current;
            }
        }
        if (expression.kind == HIRExpressionKind::Read && expression.declaration.has_value()
            && !expression.operand.has_value()) {
            const auto found = slots_by_declaration_.find(*expression.declaration);
            if (found != slots_by_declaration_.end()) {
                return found->second;
            }
            return std::nullopt;
        }
        if (expression.kind == HIRExpressionKind::Read && expression.operand.has_value()
            && expression.declaration.has_value()) {
            const auto *member = declaration(*expression.declaration);
            if (member == nullptr || member->kind != HIRDeclarationKind::Field) {
                return std::nullopt;
            }
            const auto base = lower_slot(*expression.operand);
            if (!base.has_value()) {
                return std::nullopt;
            }
            return project_slot(*base, member->id, member->type);
        }
        if (expression.kind == HIRExpressionKind::Dereference && expression.operand.has_value()) {
            const auto pointer = lower_expression(*expression.operand, false);
            if (!pointer.has_value()) {
                return std::nullopt;
            }
            return project_slot(pointer->slot.value_or(temporary_slot(pointer->type)), 0,
                expression.type, LocationProjection::Kind::Dereference, pointer->id);
        }
        if (expression.kind == HIRExpressionKind::Index && expression.operand.has_value()
            && expression.index.has_value()) {
            const auto base = lower_slot(*expression.operand);
            const auto index = lower_expression(*expression.index, false);
            if (!base.has_value() || !index.has_value())
                return std::nullopt;
            const auto slot
                = project_slot(*base, 0, expression.type, LocationProjection::Kind::Index);
            mir_.slots[slot].projections.back().index = index->id;
            return slot;
        }
        return std::nullopt;
    }

    std::optional<Value> emit(MirOpcode opcode, TypeId type, std::string text = { },
        std::vector<ValueId> operands = { }, std::vector<SlotId> slots = { },
        std::optional<SlotId> destination = std::nullopt, bool has_result = true)
    {
        MirInstruction instruction;
        instruction.id = next_instruction_++;
        instruction.opcode = opcode;
        instruction.type = type;
        instruction.text = std::move(text);
        instruction.operands = std::move(operands);
        instruction.slots = std::move(slots);
        instruction.destination = destination;
        instruction.span = active_span_;
        if (!has_result) {
            mir_.blocks[current_].instructions.push_back(std::move(instruction));
            return std::nullopt;
        }
        instruction.result = next_value_++;
        const Value result { *instruction.result, type,
            type < program_.types.size() ? category_for_type(type) : HIRValueCategory::Value,
            destination };
        mir_.blocks[current_].instructions.push_back(std::move(instruction));
        return result;
    }

    HIRValueCategory category_for_type(TypeId type) const
    {
        if (type >= program_.types.size()) {
            return HIRValueCategory::Value;
        }
        const auto kind = program_.types[type].expression.kind;
        if (kind == TypeExpr::Kind::Never)
            return HIRValueCategory::Never;
        return HIRValueCategory::Value;
    }

    std::optional<Value> load_slot(SlotId slot, bool consume)
    {
        static_cast<void>(consume);
        const auto &typed_slot = mir_.slots[slot];
        const auto slot_type = typed_slot.type;
        const bool pointer_dereference = typed_slot.projections.size() == 1
            && typed_slot.projections.front().kind == LocationProjection::Kind::Dereference;
        const auto opcode = pointer_dereference ? MirOpcode::PointerRead : MirOpcode::Read;
        const auto destination = std::nullopt;
        std::vector<ValueId> operands;
        if (pointer_dereference && typed_slot.pointer_value.has_value()) {
            operands.push_back(*typed_slot.pointer_value);
        }
        auto value = emit(opcode, slot_type, { }, std::move(operands), { slot }, destination);
        if (value.has_value())
            value->slot = slot;
        return value;
    }

    std::optional<Value> lower_expression(NodeId expression_id, bool consume)
    {
        if (expression_id >= program_.expressions.size()) {
            return std::nullopt;
        }
        const auto &expression = program_.expressions[expression_id];
        SpanScope span_scope { active_span_, active_span_ };
        active_span_ = expression.span;
        if (expression.kind == HIRExpressionKind::Panic) {
            terminate_panic();
            return std::nullopt;
        }
        if (expression.kind == HIRExpressionKind::Handle) {
            std::vector<ValueId> entries;
            for (const auto entry_id : expression.handler_entries) {
                const auto entry = lower_expression(entry_id, true);
                if (!entry.has_value())
                    return std::nullopt;
                entries.push_back(entry->id);
            }
            std::vector<ActiveHandler> handlers;
            for (const auto &binding : expression.handler_bindings) {
                if (binding.entry >= entries.size())
                    continue;
                for (const auto &operation : binding.operations)
                    handlers.push_back({ binding.effect_type, operation.name, operation.function });
            }
            emit(MirOpcode::HandleBegin, expression.type, { }, std::move(entries), { },
                std::nullopt, false);
            mir_.blocks[current_].instructions.back().handler_scope = expression.id;
            mir_.blocks[current_].instructions.back().handler_bindings
                = expression.handler_bindings;
            active_handlers_.push_back(std::move(handlers));

            std::optional<Value> body;
            handle_result_types_.push_back(expression.type);
            if (expression.operand.has_value()) {
                body = lower_expression(*expression.operand, true);
            } else {
                scopes_.emplace_back();
                for (std::size_t index = 0; index < expression.body.size(); ++index) {
                    if (mir_.blocks[current_].terminator.has_value())
                        break;
                    const auto &statement = program_.statements[expression.body[index]];
                    if (index + 1 == expression.body.size()
                        && statement.kind == HIRStatementKind::Expression
                        && statement.expression.has_value())
                        body = lower_expression(*statement.expression, true);
                    else
                        lower_statement(statement);
                }
                scopes_.pop_back();
                if (!body.has_value() && !mir_.blocks[current_].terminator.has_value())
                    body = emit(MirOpcode::Constant, expression.type, "unit");
            }
            active_handlers_.pop_back();
            handle_result_types_.pop_back();
            if (!body.has_value())
                return std::nullopt;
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
        if ((expression.kind == HIRExpressionKind::Read
                || expression.kind == HIRExpressionKind::Dereference
                || expression.kind == HIRExpressionKind::Index)
            && expression.category == HIRValueCategory::Location) {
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
            && (expression.operation == "&&" || expression.operation == "||")) {
            const auto left = lower_expression(*expression.left, false);
            if (!left.has_value())
                return std::nullopt;
            const auto right_block = new_block();
            const auto short_block = new_block();
            const auto merge_block = new_block();
            const auto merged_value = next_value_++;
            mir_.blocks[merge_block].parameters.push_back({ merged_value, expression.type });
            MirTerminator branch;
            branch.kind = MirTerminatorKind::ConditionalBranch;
            branch.span = active_span_;
            branch.span = active_span_;
            const bool conjunction = expression.operation == "&&";
            branch.operands.push_back(left->id);
            branch.successors = { edge(conjunction ? right_block : short_block, MirEdgeKind::True),
                edge(conjunction ? short_block : right_block, MirEdgeKind::False) };
            mir_.blocks[current_].terminator = std::move(branch);
            current_ = right_block;
            const auto right = lower_expression(*expression.right, false);
            if (right.has_value())
                branch_to(merge_block, MirEdgeKind::Normal, { right->id });
            current_ = short_block;
            const auto short_value
                = emit(MirOpcode::Constant, expression.type, conjunction ? "false" : "true");
            if (short_value.has_value()) {
                branch_to(merge_block, MirEdgeKind::Normal, { short_value->id });
            }
            current_ = merge_block;
            return Value { merged_value, expression.type, HIRValueCategory::Value, std::nullopt };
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
                       || expression.kind == HIRExpressionKind::SliceConstruct
                       || expression.kind == HIRExpressionKind::Unary)
            && expression.operand.has_value()) {
            const auto value = lower_expression(*expression.operand, true);
            if (!value.has_value())
                return std::nullopt;
            operands.push_back(value->id);
        } else if (expression.kind == HIRExpressionKind::SliceConstruct
            && expression.left.has_value() && expression.right.has_value()) {
            const auto pointer = lower_expression(*expression.left, true);
            const auto length = lower_expression(*expression.right, true);
            if (!pointer.has_value() || !length.has_value())
                return std::nullopt;
            operands.push_back(pointer->id);
            operands.push_back(length->id);
        } else if (expression.kind == HIRExpressionKind::Binary && expression.left.has_value()
            && expression.right.has_value()) {
            const auto left = lower_expression(*expression.left, false);
            const auto right = lower_expression(*expression.right, false);
            if (!left.has_value() || !right.has_value())
                return std::nullopt;
            operands.push_back(left->id);
            operands.push_back(right->id);
        }

        MirOpcode opcode = MirOpcode::Read;
        std::string text = expression.operation;
        switch (expression.kind) {
        case HIRExpressionKind::Integer:
        case HIRExpressionKind::String:
        case HIRExpressionKind::Boolean:
        case HIRExpressionKind::Null:
        case HIRExpressionKind::Unit:
            opcode = MirOpcode::Constant;
            break;
        case HIRExpressionKind::ConstructStruct:
            opcode = MirOpcode::ConstructStruct;
            for (const auto &field : expression.field_values)
                members.push_back(field.first);
            break;
        case HIRExpressionKind::ConstructEnum:
            opcode = MirOpcode::ConstructEnum;
            break;
        case HIRExpressionKind::Convert:
            opcode = MirOpcode::Convert;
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
        case HIRExpressionKind::Call:
            opcode = MirOpcode::Call;
            break;
        case HIRExpressionKind::Perform:
            opcode = MirOpcode::Perform;
            break;
        case HIRExpressionKind::Dereference:
            opcode = MirOpcode::PointerRead;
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
        case HIRExpressionKind::Resume:
            return std::nullopt;
        }
        const auto destination = std::nullopt;
        auto result
            = emit(opcode, expression.type, std::move(text), std::move(operands), { }, destination);
        if (result.has_value()) {
            if (expression.resolved_call.has_value()) {
                mir_.blocks[current_].instructions.back().callee
                    = expression.resolved_call->function;
                mir_.blocks[current_].instructions.back().type_arguments
                    = expression.resolved_call->type_arguments;
            }
            mir_.blocks[current_].instructions.back().effect_operation
                = expression.effect_operation;
            mir_.blocks[current_].instructions.back().effect_type = expression.effect_type;
            if (expression.kind == HIRExpressionKind::Perform && expression.effect_type.has_value()
                && expression.effect_operation.has_value()) {
                for (auto scope = active_handlers_.rbegin(); scope != active_handlers_.rend();
                    ++scope) {
                    // static handler resolution is lexical and only applies to the active handle
                    const auto found = std::find_if(
                        scope->rbegin(), scope->rend(), [&](const ActiveHandler &handler) {
                            return handler.effect == *expression.effect_type
                                && handler.operation == *expression.effect_operation;
                        });
                    if (found == scope->rend())
                        continue;
                    auto &instruction = mir_.blocks[current_].instructions.back();
                    instruction.static_handler = found->function;
                    break;
                }
            }
            if ((expression.kind == HIRExpressionKind::TypeSize
                    || expression.kind == HIRExpressionKind::TypeAlignment)
                && expression.layout_type.has_value()) {
                mir_.blocks[current_].instructions.back().type_arguments
                    = { *expression.layout_type };
            }
            if (expression.kind == HIRExpressionKind::Perform && !handle_result_types_.empty())
                mir_.blocks[current_].instructions.back().continuation_result_type
                    = handle_result_types_.back();
            mir_.blocks[current_].instructions.back().variant = expression.variant;
            mir_.blocks[current_].instructions.back().members = std::move(members);
        }
        (void)consume;
        return result;
    }

    std::vector<NodeId> lower_statements(const std::vector<NodeId> &statements, bool scope)
    {
        if (scope) {
            scopes_.emplace_back();
            mir_.blocks[current_].scope_depth = static_cast<std::uint32_t>(scopes_.size() - 1);
        }
        for (const auto statement_id : statements) {
            if (mir_.blocks[current_].terminator.has_value())
                break;
            lower_statement(program_.statements[statement_id]);
        }
        std::vector<NodeId> result;
        if (scope) {
            scopes_.pop_back();
        }
        return result;
    }

    void lower_statement(const HIRStatement &statement)
    {
        SpanScope span_scope { active_span_, active_span_ };
        active_span_ = statement.span;
        if (statement.kind == HIRStatementKind::Local && statement.binding.has_value()) {
            const auto &binding = *statement.binding;
            const auto slot = make_slot(LocationRootKind::Local, binding.declaration, binding.type);
            slots_by_declaration_.emplace(binding.declaration, slot);
            scopes_.back().push_back(slot);
            const auto initial = statement.expression.has_value()
                ? lower_expression(*statement.expression, true)
                : std::nullopt;
            if (initial.has_value())
                emit(MirOpcode::Initialize, binding.type, { }, { initial->id },
                    { initial->slot.value_or(slot) }, slot, false);
            if (initial.has_value() && initial->slot.has_value()) { }
            return;
        }
        if (statement.kind == HIRStatementKind::Return) {
            MirTerminator terminator;
            terminator.kind = MirTerminatorKind::Return;
            terminator.span = active_span_;
            if (statement.expression.has_value()) {
                const auto value = lower_expression(*statement.expression, true);
                if (!value.has_value())
                    return;
                terminator.operands.push_back(value->id);
            }
            mir_.blocks[current_].terminator = std::move(terminator);
            return;
        }
        if (statement.kind == HIRStatementKind::Assignment) {
            const auto destination = statement.expression.has_value()
                ? lower_slot(*statement.expression)
                : std::nullopt;
            if (!destination.has_value() || !statement.second_expression.has_value())
                return;
            const auto value = lower_expression(*statement.second_expression, true);
            if (!value.has_value())
                return;
            const auto &destination_projections = mir_.slots[*destination].projections;
            const bool pointer_dereference = destination_projections.size() == 1
                && destination_projections.front().kind == LocationProjection::Kind::Dereference;
            std::vector<ValueId> operands;
            if (pointer_dereference && mir_.slots[*destination].pointer_value.has_value()) {
                operands.push_back(*mir_.slots[*destination].pointer_value);
            }
            operands.push_back(value->id);
            emit(pointer_dereference ? MirOpcode::PointerWrite : MirOpcode::Assign,
                mir_.slots[*destination].type, { }, std::move(operands),
                { *destination, value->slot.value_or(*destination) }, *destination, false);
            if (value->slot.has_value()) { }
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
            if (!statement.expression.has_value())
                return;
            const auto condition = lower_expression(*statement.expression, false);
            if (!condition.has_value())
                return;
            const auto body = new_block();
            const auto exit = new_block();
            MirTerminator branch;
            branch.kind = MirTerminatorKind::ConditionalBranch;
            branch.operands.push_back(condition->id);
            branch.successors = { edge(body, MirEdgeKind::True), edge(exit, MirEdgeKind::False) };
            mir_.blocks[current_].terminator = std::move(branch);
            loops_.push_back({ header, exit });
            current_ = body;
            lower_statements(statement.body, true);
            branch_to(header, MirEdgeKind::LoopBack);
            loops_.pop_back();
            current_ = exit;
            return;
        }
        if (statement.kind == HIRStatementKind::Switch) {
            if (!statement.expression.has_value())
                return;
            const auto scrutinee_slot = lower_slot(*statement.expression);
            const auto value = lower_expression(*statement.expression, false);
            if (!value.has_value())
                return;
            auto source_slot = scrutinee_slot.has_value() ? scrutinee_slot : value->slot;
            if (!source_slot.has_value()) {
                source_slot = temporary_slot(value->type);
                emit(MirOpcode::Initialize, value->type, { }, { value->id }, { }, source_slot,
                    false);
            }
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
                scopes_.emplace_back();
                mir_.blocks[current_].scope_depth = static_cast<std::uint32_t>(scopes_.size() - 1);
                const auto &clause = statement.cases[i];
                if (clause.binding.has_value()) {
                    const auto binding = *clause.binding;
                    const auto slot
                        = make_slot(LocationRootKind::Local, binding.declaration, binding.type);
                    slots_by_declaration_.emplace(binding.declaration, slot);
                    scopes_.back().push_back(slot);
                    if (source_slot.has_value()) {
                        emit(MirOpcode::Read, binding.type, { }, { value->id }, { *source_slot },
                            slot, false);
                        mir_.blocks[current_].instructions.back().variant = clause.variant;
                    }
                }
                lower_statements(clause.body, false);
                scopes_.pop_back();
                branch_to(merge);
            }
            current_ = merge;
            return;
        }
        if ((statement.kind == HIRStatementKind::Break
                || statement.kind == HIRStatementKind::Continue)
            && !loops_.empty()) {
            branch_to(statement.kind == HIRStatementKind::Break ? loops_.back().exit
                                                                : loops_.back().condition,
                statement.kind == HIRStatementKind::Break ? MirEdgeKind::Break
                                                          : MirEdgeKind::Continue);
        }
    }

    MirEdge edge(BlockId target, MirEdgeKind kind)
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
            .parameters = { } });
        mir_.blocks.back().span = active_span_;
        return id;
    }

    void branch_to(BlockId target, MirEdgeKind kind = MirEdgeKind::Normal,
        std::vector<ValueId> arguments = { })
    {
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
    HIRBuilder(const std::vector<SourceFile> &files,
        const std::unordered_map<const Expr *, TypeExpr> &expression_types,
        const std::unordered_map<const Expr *, std::string> &integer_constants,
        const std::unordered_map<const Expr *, bool> &boolean_constants,
        const std::unordered_map<const Expr *, HIRValueCategory> &expression_categories,
        const std::unordered_map<const Expr *, std::vector<TypeExpr>> &expression_type_arguments,
        const std::unordered_map<const Expr *, ResolvedExpression> &resolved_expressions,
        const std::unordered_map<const EnumPattern *, const VariantDecl *> &resolved_patterns,
        const std::unordered_map<const TypeExpr *, const TypeDecl *> &resolved_type_references,
        const std::unordered_map<const Expr *, TypeExpr> &effect_calls,
        const std::unordered_map<const Expr *, std::vector<ResolvedHandlerSelection>>
            &handler_selections)
        : files_(files)
        , expression_types_(expression_types)
        , integer_constants_(integer_constants)
        , boolean_constants_(boolean_constants)
        , expression_categories_(expression_categories)
        , expression_type_arguments_(expression_type_arguments)
        , resolved_expressions_(resolved_expressions)
        , resolved_patterns_(resolved_patterns)
        , resolved_type_references_(resolved_type_references)
        , effect_calls_(effect_calls)
        , handler_selections_(handler_selections)
    {
    }

    HIRProgram build()
    {
        register_core_types();
        predeclare();
        for (std::size_t file = 0; file < files_.size(); ++file) {
            for (std::size_t index = 0; index < files_[file].declarations.size(); ++index) {
                if (const auto *function
                    = std::get_if<FuncDecl>(&files_[file].declarations[index].value)) {
                    build_function(*function, function_ids_.at(function), file);
                }
            }
        }
        instantiate_generic_types();
        finalize_semantic_operands();
        return std::move(program_);
    }

private:
    [[nodiscard]] TypeExpr resolve_type_identity(const TypeExpr &source) const
    {
        TypeExpr type = source;
        if (const auto found = resolved_type_references_.find(&source);
            found != resolved_type_references_.end()) {
            type.declaration = found->second;
        } else if (type.declaration == nullptr && type.kind == TypeExpr::Kind::Named) {
            if (const auto core = core_declarations_by_name_.find(type.name);
                core != core_declarations_by_name_.end()) {
                type.declaration = core->second;
            }
        }
        if (type.kind == TypeExpr::Kind::Named && type.declaration != nullptr)
            type.name = type.declaration->name;
        if (type.kind == TypeExpr::Kind::Named && type.effect_declaration != nullptr)
            type.name = type.effect_declaration->name;
        if (type.kind == TypeExpr::Kind::Pointer && !type.name.empty()) {
            TypeExpr pointee { TypeExpr::Kind::Named, type.name, type.arguments, type.span };
            pointee.declaration = type.declaration;
            pointee = resolve_type_identity(pointee);
            type.name = pointee.name;
            type.arguments = pointee.arguments;
            return type;
        }
        for (std::size_t index = 0; index < source.arguments.size(); ++index) {
            type.arguments[index] = resolve_type_identity(source.arguments[index]);
        }
        return type;
    }

    [[nodiscard]] TypeId intern_type(const TypeExpr &source)
    {
        const auto resolved = resolve_type_identity(source);
        const auto id = ryo::compiler::intern_type(program_, resolved);
        if (resolved.kind == TypeExpr::Kind::Slice) {
            if (program_.types[id].fields.empty() && resolved.arguments.size() == 1) {
                static_cast<void>(intern_type(resolved.arguments.front()));
                TypeExpr pointer;
                pointer.kind = TypeExpr::Kind::Pointer;
                if (resolved.arguments.front().kind == TypeExpr::Kind::Named) {
                    pointer.name = resolved.arguments.front().name;
                    pointer.arguments = resolved.arguments.front().arguments;
                } else {
                    pointer.arguments.push_back(resolved.arguments.front());
                }
                const auto pointer_type = intern_type(pointer);
                const auto usize_type
                    = intern_type(TypeExpr { TypeExpr::Kind::Named, "usize", { }, { } });
                const auto ptr = slice_field_declarations_.try_emplace("ptr");
                if (ptr.second)
                    ptr.first->second
                        = add_declaration(HIRDeclarationKind::Field, "ptr", pointer_type);
                const auto len = slice_field_declarations_.try_emplace("len");
                if (len.second)
                    len.first->second
                        = add_declaration(HIRDeclarationKind::Field, "len", usize_type);
                const auto ptr_declaration = ptr.first->second;
                const auto len_declaration = len.first->second;
                program_.types[id].fields.push_back(
                    { ptr_declaration, "ptr", pointer_type, false, resolved.span });
                program_.types[id].fields.push_back(
                    { len_declaration, "len", usize_type, false, resolved.span });
            }
        }
        populate_effect_methods(id, resolved);
        return id;
    }

    [[nodiscard]] std::optional<TypeId> dereferenced_type(TypeId type)
    {
        std::unordered_set<TypeId> seen;
        while (type < program_.types.size() && seen.insert(type).second) {
            const auto &record = program_.types[type];
            if (record.declaration_kind != TypeDecl::Kind::Alias || !record.underlying.has_value())
                break;
            type = *record.underlying;
        }
        if (type >= program_.types.size())
            return std::nullopt;
        const auto &pointer = program_.types[type].expression;
        if (pointer.kind != TypeExpr::Kind::Pointer)
            return std::nullopt;
        if (pointer.name.empty() && pointer.arguments.size() == 1)
            return intern_type(pointer.arguments.front());
        TypeExpr pointee = pointer;
        pointee.kind = TypeExpr::Kind::Named;
        return intern_type(pointee);
    }

    void populate_effect_methods(TypeId id, const TypeExpr &effect_type)
    {
        if (effect_type.kind != TypeExpr::Kind::Named)
            return;
        const auto found = effect_declarations_by_name_.find(effect_type.effect_declaration);
        if (found == effect_declarations_by_name_.end())
            return;
        auto &type = program_.types[id];
        if (!type.interface_methods.empty())
            return;
        const auto &effect = *found->second;
        for (const auto &operation : effect.operations) {
            HIRInterfaceMethod method;
            method.name = operation.name;
            method.span = operation.span;
            for (const auto &parameter : operation.parameters) {
                const auto substituted
                    = substitute_type(parameter.type, effect.parameters, effect_type.arguments);
                method.parameter_types.push_back(intern_type(substituted));
                method.variadic.push_back(parameter.variadic);
            }
            if (operation.return_type.has_value()) {
                const auto substituted = substitute_type(
                    *operation.return_type, effect.parameters, effect_type.arguments);
                method.return_type = intern_type(substituted);
            }
            type.interface_methods.push_back(std::move(method));
        }
    }

    void register_core_types()
    {
        const auto &core = core_declarations();
        for (const auto &declaration : core) {
            core_declarations_by_name_.emplace(declaration.name, &declaration);
        }
        for (const auto &source_declaration : core) {
            TypeExpr core_type { TypeExpr::Kind::Named, source_declaration.name, { }, { } };
            core_type.declaration = &source_declaration;
            const auto type = intern_type(core_type);
            if (types_by_name_.contains(source_declaration.name))
                continue;
            program_.types[type].declaration_kind = source_declaration.kind;
            const auto *primitive
                = source_declaration.is_primitive ? core_primitive(source_declaration) : nullptr;
            program_.types[type].parameters.clear();
            program_.types[type].parameters = source_declaration.parameters;
            if (primitive != nullptr) {
                program_.types[type].layout = primitive->layout;
            }
            const auto declaration_id = add_declaration(
                HIRDeclarationKind::Type, source_declaration.name, type, std::nullopt, { });
            program_.types[type].declaration = declaration_id;
            types_by_name_.insert_or_assign(source_declaration.name, declaration_id);
        }
        for (const auto &effect : core_effects())
            effect_declarations_by_name_.emplace(&effect, &effect);
        for (const auto &value : core_values()) {
            const auto type = types_by_name_.find(value.type);
            if (type == types_by_name_.end())
                continue;
            const auto declaration = add_declaration(HIRDeclarationKind::Value, value.name,
                program_.declarations[type->second].type, std::nullopt, { });
            values_by_name_.insert_or_assign(value.name, declaration);
        }
    }

    const std::vector<SourceFile> &files_;
    const std::unordered_map<const Expr *, TypeExpr> &expression_types_;
    const std::unordered_map<const Expr *, std::string> &integer_constants_;
    const std::unordered_map<const Expr *, bool> &boolean_constants_;
    const std::unordered_map<const Expr *, HIRValueCategory> &expression_categories_;
    const std::unordered_map<const Expr *, std::vector<TypeExpr>> &expression_type_arguments_;
    const std::unordered_map<const Expr *, ResolvedExpression> &resolved_expressions_;
    const std::unordered_map<const EnumPattern *, const VariantDecl *> &resolved_patterns_;
    const std::unordered_map<const TypeExpr *, const TypeDecl *> &resolved_type_references_;
    const std::unordered_map<const Expr *, TypeExpr> &effect_calls_;
    const std::unordered_map<const Expr *, std::vector<ResolvedHandlerSelection>>
        &handler_selections_;
    std::unordered_map<std::string, const TypeDecl *> core_declarations_by_name_;
    std::unordered_map<const EffectDecl *, const EffectDecl *> effect_declarations_by_name_;
    HIRProgram program_;
    DeclarationId next_declaration_ = 0;
    FunctionId next_function_ = 0;
    std::unordered_map<const FuncDecl *, DeclarationId> function_declarations_;
    std::unordered_map<const FuncDecl *, FunctionId> function_ids_;
    std::unordered_map<FunctionId, const FuncDecl *> function_sources_;
    std::unordered_map<const TypeDecl *, DeclarationId> type_declarations_;
    std::unordered_map<const VariantDecl *, DeclarationId> variant_declarations_;
    std::unordered_map<std::string, DeclarationId> slice_field_declarations_;
    std::unordered_map<std::string, DeclarationId> functions_by_name_;
    std::unordered_map<std::string, DeclarationId> types_by_name_;
    std::unordered_map<std::string, DeclarationId> values_by_name_;
    std::unordered_map<std::string, DeclarationId> methods_by_name_;
    std::vector<std::unordered_map<std::string, DeclarationId>> scopes_;
    DeclarationId current_function_declaration_ = 0;
    std::size_t current_file_ = 0;

    [[nodiscard]] const HIRDeclaration *find_declaration(DeclarationId id) const
    {
        const auto found = std::find_if(program_.declarations.begin(), program_.declarations.end(),
            [id](const HIRDeclaration &declaration) { return declaration.id == id; });
        return found == program_.declarations.end() ? nullptr : &*found;
    }

    std::optional<HIRLocationPath> location_for(NodeId id)
    {
        if (id >= program_.expressions.size())
            return std::nullopt;
        auto &expression = program_.expressions[id];
        if (expression.location.has_value())
            return expression.location;
        if (expression.kind == HIRExpressionKind::ConstructStruct
            && expression.category == HIRValueCategory::Location) {
            expression.location
                = HIRLocationPath { HIRLocationRoot { HIRLocationRoot::Kind::Temporary,
                                        std::nullopt, id, std::nullopt },
                      { }, expression.type, expression.type };
            return expression.location;
        }
        if (expression.kind == HIRExpressionKind::Read && expression.declaration.has_value()
            && expression.operand.has_value()) {
            auto base = location_for(*expression.operand);
            const auto *field = find_declaration(*expression.declaration);
            if (!base.has_value() || field == nullptr)
                return std::nullopt;
            base->projections.push_back(
                { HIRLocationProjection::Kind::Field, field->id, std::nullopt });
            base->result_type = field->type;
            expression.location = *base;
            return expression.location;
        }
        if (expression.kind == HIRExpressionKind::Read && expression.declaration.has_value()) {
            const auto *declaration = find_declaration(*expression.declaration);
            if (declaration == nullptr || declaration->kind == HIRDeclarationKind::Field
                || declaration->kind == HIRDeclarationKind::Variant)
                return std::nullopt;
            HIRLocationRoot::Kind root = HIRLocationRoot::Kind::Local;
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
            return expression.location;
        }
        if (expression.kind == HIRExpressionKind::Dereference && expression.operand.has_value()) {
            HIRLocationPath path;
            path.root.kind = HIRLocationRoot::Kind::Indirect;
            path.root.pointer_value = expression.operand;
            path.root_type = expression.type;
            path.result_type = expression.type;
            expression.location = path;
            return path;
        }
        if (expression.kind == HIRExpressionKind::Index && expression.operand.has_value()
            && expression.index.has_value()) {
            auto base = location_for(*expression.operand);
            if (!base.has_value())
                return std::nullopt;
            base->projections.push_back(
                { HIRLocationProjection::Kind::Index, 0, expression.index });
            base->result_type = expression.type;
            expression.location = *base;
            return expression.location;
        }
        return std::nullopt;
    }

    void finalize_semantic_operands()
    {
        for (NodeId id = 0; id < program_.expressions.size(); ++id) {
            auto &expression = program_.expressions[id];
            if (expression.category == HIRValueCategory::Location) {
                if (auto path = location_for(id); path.has_value()) {
                    expression.location->result_type = expression.type;
                }
            }
            if (expression.kind == HIRExpressionKind::AddressOf
                || expression.kind == HIRExpressionKind::Unary
                || expression.kind == HIRExpressionKind::Convert) { }
        }
    }

    DeclarationId add_declaration(HIRDeclarationKind kind, std::string name, TypeId type,
        std::optional<DeclarationId> parent = std::nullopt, SourceSpan span = { })
    {
        const auto id = next_declaration_++;
        span.file_index = current_file_;
        program_.declarations.push_back(
            { id, kind, std::move(name), current_file_, parent, type, span });
        return id;
    }

    TypeExpr substitute_type(const TypeExpr &type, const std::vector<std::string> &parameters,
        const std::vector<TypeExpr> &arguments) const
    {
        if (type.kind == TypeExpr::Kind::Named) {
            const auto parameter = std::find(parameters.begin(), parameters.end(), type.name);
            if (parameter != parameters.end()) {
                const auto index = static_cast<std::size_t>(parameter - parameters.begin());
                if (index < arguments.size())
                    return arguments[index];
            }
        }
        auto result = type;
        if (type.kind != TypeExpr::Kind::Named && type.arguments.empty()) {
            const auto parameter = std::find(parameters.begin(), parameters.end(), type.name);
            if (parameter != parameters.end()) {
                const auto index = static_cast<std::size_t>(parameter - parameters.begin());
                if (index < arguments.size()) {
                    result.name = arguments[index].name;
                    result.arguments = arguments[index].arguments;
                }
            }
        }
        for (auto &argument : result.arguments) {
            argument = substitute_type(argument, parameters, arguments);
        }
        return result;
    }

    void instantiate_generic_types()
    {
        for (std::size_t index = 0; index < program_.types.size(); ++index) {
            const auto expression = program_.types[index].expression;
            if (expression.kind != TypeExpr::Kind::Named || expression.arguments.empty()
                || !program_.types[index].parameters.empty())
                continue;
            const auto declaration = std::find_if(
                program_.types.begin(), program_.types.end(), [&](const HIRType &candidate) {
                    return candidate.id != index
                        && candidate.expression.kind == TypeExpr::Kind::Named
                        && (expression.declaration != nullptr
                                ? candidate.expression.declaration == expression.declaration
                                : candidate.expression.declaration == nullptr
                                    && candidate.expression.name == expression.name)
                        && candidate.expression.arguments.empty()
                        && candidate.parameters.size() == expression.arguments.size()
                        && (candidate.declaration_kind == TypeDecl::Kind::Enum
                            || candidate.declaration_kind == TypeDecl::Kind::Struct);
                });
            if (declaration == program_.types.end())
                continue;
            const auto parameters = declaration->parameters;
            const auto variants = declaration->variants;
            const auto fields = declaration->fields;
            const auto underlying = declaration->underlying;
            const auto kind = declaration->declaration_kind;
            program_.types[index].parameters = parameters;
            program_.types[index].parameter_constraints = declaration->parameter_constraints;
            program_.types[index].declaration = declaration->declaration;
            program_.types[index].declaration_kind = kind;
            program_.types[index].fields.clear();
            program_.types[index].variants.clear();
            program_.types[index].underlying.reset();
            for (const auto &field : fields) {
                const auto &field_type = program_.types[field.type].expression;
                const auto instantiated
                    = substitute_type(field_type, parameters, expression.arguments);
                program_.types[index].fields.push_back({ field.declaration, field.name,
                    intern_type(instantiated), field.is_private, field.span });
            }
            for (const auto &variant : variants) {
                auto payload = variant.payload;
                if (payload.has_value()) {
                    const auto payload_expression = program_.types[*payload].expression;
                    payload = intern_type(
                        substitute_type(payload_expression, parameters, expression.arguments));
                }
                program_.types[index].variants.push_back(
                    { variant.declaration, variant.name, payload, variant.span });
            }
            if (underlying.has_value()) {
                const auto underlying_expression = program_.types[*underlying].expression;
                program_.types[index].underlying = intern_type(
                    substitute_type(underlying_expression, parameters, expression.arguments));
            }
        }
    }

    void predeclare()
    {
        for (const auto &file : files_) {
            for (const auto &top : file.declarations) {
                if (const auto *effect = std::get_if<EffectDecl>(&top.value)) {
                    effect_declarations_by_name_.insert_or_assign(effect, effect);
                }
            }
        }
        for (std::size_t file = 0; file < files_.size(); ++file) {
            current_file_ = file;
            for (const auto &top : files_[file].declarations) {
                if (const auto *type = std::get_if<TypeDecl>(&top.value)) {
                    TypeExpr declared_type { TypeExpr::Kind::Named, type->name, { }, type->span };
                    declared_type.declaration = type;
                    const auto type_id = intern_type(declared_type);
                    const auto declaration = add_declaration(
                        HIRDeclarationKind::Type, type->name, type_id, std::nullopt, type->span);
                    type_declarations_.emplace(type, declaration);
                    for (auto &record : program_.types) {
                        if (record.expression.declaration == type)
                            record.declaration = declaration;
                    }
                    program_.types[type_id].declaration = declaration;
                    types_by_name_.insert_or_assign(type->name, declaration);
                    program_.types[type_id].fields.clear();
                    program_.types[type_id].variants.clear();
                    program_.types[type_id].interface_methods.clear();
                    program_.types[type_id].embedded_interfaces.clear();
                    program_.types[type_id].underlying.reset();
                    program_.types[type_id].layout.reset();
                    program_.types[type_id].declaration_kind = type->kind;
                    program_.types[type_id].span = type->span;
                    program_.types[type_id].span.file_index = current_file_;
                    program_.types[type_id].parameters = type->parameters;
                    program_.types[type_id].parameter_constraints = type->parameter_constraints;
                    if (type->underlying.has_value()) {
                        const auto underlying = intern_type(*type->underlying);
                        program_.types[type_id].underlying = underlying;
                    }
                    for (const auto &field : type->fields) {
                        const auto field_type = intern_type(field.type);
                        auto field_span = field.span;
                        field_span.file_index = current_file_;
                        const auto field_id = add_declaration(HIRDeclarationKind::Field, field.name,
                            field_type, declaration, field_span);
                        program_.types[type_id].fields.push_back(
                            { field_id, field.name, field_type, field.is_private, field_span });
                    }
                    for (const auto &variant : type->variants) {
                        auto variant_span = variant.span;
                        variant_span.file_index = current_file_;
                        const auto payload = variant.payload.has_value()
                            ? std::optional<TypeId> { intern_type(*variant.payload) }
                            : std::nullopt;
                        const auto variant_id = add_declaration(HIRDeclarationKind::Variant,
                            variant.name, payload.value_or(type_id), declaration, variant_span);
                        variant_declarations_.insert_or_assign(&variant, variant_id);
                        program_.types[type_id].variants.push_back(
                            { variant_id, variant.name, payload, variant_span });
                    }
                    for (const auto &method : type->interface_methods) {
                        HIRInterfaceMethod lowered_method;
                        lowered_method.name = method.name;
                        lowered_method.span = method.span;
                        for (const auto &parameter : method.parameters) {
                            lowered_method.parameter_types.push_back(intern_type(parameter.type));
                            lowered_method.variadic.push_back(parameter.variadic);
                        }
                        if (method.return_type.has_value()) {
                            lowered_method.return_type = intern_type(*method.return_type);
                        }
                        program_.types[type_id].interface_methods.push_back(
                            std::move(lowered_method));
                    }
                    for (const auto &embedded : type->embedded_interfaces) {
                        program_.types[type_id].embedded_interfaces.push_back(
                            intern_type(embedded));
                    }
                } else if (const auto *function_pointer = std::get_if<FuncDecl>(&top.value)) {
                    const auto &function = *function_pointer;
                    const auto function_id = next_function_++;
                    const auto return_type = intern_type(function.return_type.value_or(
                        TypeExpr { TypeExpr::Kind::Unit, { }, { }, { } }));
                    const auto declaration = add_declaration(HIRDeclarationKind::Function,
                        function.name, return_type, std::nullopt, function.span);
                    function_declarations_.emplace(&function, declaration);
                    function_ids_.emplace(&function, function_id);
                    function_sources_.emplace(function_id, &function);
                    if (function.receiver.has_value()) {
                        methods_by_name_.emplace(
                            function.receiver->type.name + "." + function.name, declaration);
                    } else if (function.method_owner.has_value()) {
                        methods_by_name_.emplace(
                            function.method_owner->name + "." + function.name, declaration);
                    } else {
                        functions_by_name_.emplace(function.name, declaration);
                    }
                }
            }
        }
    }

    HIRParameter add_parameter(const Parameter &parameter, HIRDeclarationKind kind)
    {
        const auto type = intern_type(parameter.type);
        const auto declaration = add_declaration(
            kind, parameter.name, type, current_function_declaration_, parameter.span);
        scopes_.back().emplace(parameter.name, declaration);
        auto span = parameter.span;
        span.file_index = current_file_;
        return { declaration, parameter.name, type, span };
    }

    void build_function(const FuncDecl &function, FunctionId function_id, std::size_t file)
    {
        current_file_ = file;
        current_function_declaration_ = function_declarations_.at(&function);
        scopes_.clear();
        scopes_.emplace_back();
        HIRFunction typed;
        typed.id = function_id;
        typed.declaration = current_function_declaration_;
        typed.file_index = file;
        typed.name = function.name;
        typed.type_parameters = function.type_parameters;
        typed.type_parameter_constraints = function.type_parameter_constraints;
        typed.is_private = function.is_private;
        typed.is_handler = function.is_handler;
        typed.external_symbol = function.external_symbol;
        typed.span = function.span;
        typed.span.file_index = file;
        typed.return_type = intern_type(
            function.return_type.value_or(TypeExpr { TypeExpr::Kind::Unit, { }, { }, { } }));
        if (function.uses.has_value())
            for (const auto &effect : *function.uses)
                typed.effect_bounds.push_back(intern_type(effect));
        if (function.receiver.has_value()) {
            typed.receiver = add_parameter(*function.receiver, HIRDeclarationKind::Parameter);
        }
        for (const auto &parameter : function.parameters) {
            typed.parameters.push_back(add_parameter(parameter, HIRDeclarationKind::Parameter));
        }
        const bool handler_is_selected = !function.is_handler
            || std::ranges::any_of(handler_selections_, [&](const auto &selection) {
                   return std::ranges::any_of(selection.second, [&](const auto &resolved) {
                       return std::ranges::any_of(resolved.operations,
                           [&](const auto &operation) { return operation.handler == &function; });
                   });
               });
        if (!function.external_symbol.has_value() && handler_is_selected)
            typed.body = build_statements(function.body, false);
        program_.functions.push_back(std::move(typed));
        scopes_.clear();
    }

    std::vector<NodeId> build_statements(const std::vector<StmtPtr> &statements, bool new_scope)
    {
        if (new_scope) {
            scopes_.emplace_back();
        }
        std::vector<NodeId> result;
        for (const auto &source : statements) {
            HIRStatement typed;
            typed.kind = source->kind == Stmt::Kind::Local ? HIRStatementKind::Local
                : source->kind == Stmt::Kind::Assignment   ? HIRStatementKind::Assignment
                : source->kind == Stmt::Kind::Expression   ? HIRStatementKind::Expression
                : source->kind == Stmt::Kind::If           ? HIRStatementKind::If
                : source->kind == Stmt::Kind::While        ? HIRStatementKind::While
                : source->kind == Stmt::Kind::Switch       ? HIRStatementKind::Switch
                : source->kind == Stmt::Kind::Break        ? HIRStatementKind::Break
                : source->kind == Stmt::Kind::Continue     ? HIRStatementKind::Continue
                                                           : HIRStatementKind::Return;
            if (source->pattern.has_value()) {
                typed.kind = HIRStatementKind::Switch;
                typed.is_if_case = true;
            }
            typed.name = source->name;
            typed.span = source->span;
            typed.span.file_index = current_file_;
            if (source->expression != nullptr) {
                const auto expected
                    = source->kind == Stmt::Kind::Local && source->declared_type.has_value()
                    ? std::optional<TypeId> { intern_type(*source->declared_type) }
                    : std::nullopt;
                typed.expression = build_expression(*source->expression, expected);
            }
            if (source->second_expression != nullptr) {
                const auto expected
                    = source->kind == Stmt::Kind::Assignment && typed.expression.has_value()
                    ? std::optional<TypeId> { program_.expressions[*typed.expression].type }
                    : std::nullopt;
                typed.second_expression = build_expression(*source->second_expression, expected);
            }
            if (source->kind == Stmt::Kind::Local && typed.expression.has_value()) {
                const auto type = source->declared_type.has_value()
                    ? intern_type(*source->declared_type)
                    : program_.expressions[*typed.expression].type;
                const auto declaration = add_declaration(HIRDeclarationKind::Local, source->name,
                    type, current_function_declaration_, source->span);
                scopes_.back().insert_or_assign(source->name, declaration);
                typed.binding = HIRParameter { declaration, source->name, type,
                    { current_file_, source->span.begin_offset, source->span.end_offset } };
            }
            if ((source->kind == Stmt::Kind::If || source->kind == Stmt::Kind::While)
                && !source->pattern.has_value()) {
                typed.body = build_statements(source->body, true);
                typed.else_body = build_statements(source->else_body, true);
            }
            if (source->kind == Stmt::Kind::Switch || source->pattern.has_value()) {
                const auto switch_type = typed.expression.has_value()
                    ? program_.types[program_.expressions[*typed.expression].type].expression
                    : TypeExpr { };
                std::vector<const EnumPattern *> patterns;
                std::vector<const std::vector<StmtPtr> *> bodies;
                if (source->pattern.has_value()) {
                    patterns.push_back(&*source->pattern);
                    bodies.push_back(&source->body);
                } else {
                    for (const auto &source_case : source->cases) {
                        patterns.push_back(&source_case.pattern);
                        bodies.push_back(&source_case.body);
                    }
                }
                for (std::size_t case_index = 0; case_index < patterns.size(); ++case_index) {
                    HIRSwitchCase clause;
                    const auto &pattern = *patterns[case_index];
                    const auto resolved_pattern = resolved_patterns_.find(&pattern);
                    clause.variant = resolved_pattern != resolved_patterns_.end()
                        ? variant_declarations_.at(resolved_pattern->second)
                        : resolve_variant(switch_type, pattern.variant);
                    clause.discard_payload = pattern.discard;
                    scopes_.emplace_back();
                    if (pattern.binding.has_value()) {
                        const auto payload_type
                            = variant_payload_type(switch_type, pattern.variant).value_or(0);
                        const auto declaration
                            = add_declaration(HIRDeclarationKind::Local, *pattern.binding,
                                payload_type, current_function_declaration_, pattern.span);
                        scopes_.back().emplace(*pattern.binding, declaration);
                        clause.binding = HIRParameter { declaration, *pattern.binding, payload_type,
                            { current_file_, pattern.span.begin_offset, pattern.span.end_offset } };
                    }
                    clause.body = build_statements(*bodies[case_index], false);
                    scopes_.pop_back();
                    typed.cases.push_back(std::move(clause));
                }
                if (source->pattern.has_value() && typed.expression.has_value()) {
                    const auto type = std::find_if(program_.types.begin(), program_.types.end(),
                        [&](const HIRType &candidate) {
                            return candidate.expression.kind == TypeExpr::Kind::Named
                                && (switch_type.declaration != nullptr
                                        ? candidate.expression.declaration
                                            == switch_type.declaration
                                        : candidate.expression.name == switch_type.name);
                        });
                    if (type != program_.types.end()) {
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

    NodeId build_expression(const Expr &source, std::optional<TypeId> expected_type = std::nullopt)
    {
        const auto resolved_it = resolved_expressions_.find(&source);
        const ResolvedExpression empty_resolution;
        const auto &resolution
            = resolved_it == resolved_expressions_.end() ? empty_resolution : resolved_it->second;
        HIRExpression typed;
        typed.id = static_cast<NodeId>(program_.expressions.size());
        typed.span = source.span;
        typed.span.file_index = current_file_;
        typed.kind = source.kind == Expr::Kind::Integer ? HIRExpressionKind::Integer
            : source.kind == Expr::Kind::String         ? HIRExpressionKind::String
            : source.kind == Expr::Kind::Boolean        ? HIRExpressionKind::Boolean
            : source.kind == Expr::Kind::Null           ? HIRExpressionKind::Null
            : source.kind == Expr::Kind::Unit           ? HIRExpressionKind::Unit
            : source.kind == Expr::Kind::Name           ? HIRExpressionKind::Read
            : source.kind == Expr::Kind::Selector       ? HIRExpressionKind::Read
            : source.kind == Expr::Kind::StructLiteral  ? HIRExpressionKind::ConstructStruct
            : source.kind == Expr::Kind::Unary && source.value == "&" ? HIRExpressionKind::AddressOf
            : source.kind == Expr::Kind::Unary && source.value == "*"
            ? HIRExpressionKind::Dereference
            : source.kind == Expr::Kind::Unary  ? HIRExpressionKind::Unary
            : source.kind == Expr::Kind::Index  ? HIRExpressionKind::Index
            : source.kind == Expr::Kind::Binary ? HIRExpressionKind::Binary
            : source.kind == Expr::Kind::Handle ? HIRExpressionKind::Handle
            : source.kind == Expr::Kind::Resume ? HIRExpressionKind::Resume
                                                : HIRExpressionKind::Call;
        if (source.constructed_type.has_value()) {
            typed.kind = HIRExpressionKind::SliceConstruct;
            typed.type = intern_type(*source.constructed_type);
        }
        if (resolution.type != nullptr) {
            const auto found = type_declarations_.find(resolution.type);
            if (found != type_declarations_.end())
                typed.declaration = found->second;
        }
        typed.literal = source.value;
        typed.operation = source.value;
        if (const auto found = expression_types_.find(&source); found != expression_types_.end()) {
            typed.type = intern_type(found->second);
        } else if (expected_type.has_value()) {
            typed.type = *expected_type;
        }
        if (resolution.type != nullptr && typed.type < program_.types.size()) {
            auto resolved = program_.types[typed.type].expression;
            if (resolved.kind == TypeExpr::Kind::Named) {
                resolved.declaration = resolution.type;
                typed.type = intern_type(resolved);
            }
        }
        if (const auto found = expression_categories_.find(&source);
            found != expression_categories_.end()) {
            typed.category = found->second;
        }
        if (const auto constant = integer_constants_.find(&source);
            constant != integer_constants_.end()) {
            typed.kind = HIRExpressionKind::Integer;
            typed.literal = constant->second;
            typed.operation = constant->second;
            program_.expressions.push_back(std::move(typed));
            return static_cast<NodeId>(program_.expressions.size() - 1);
        }
        if (const auto constant = boolean_constants_.find(&source);
            constant != boolean_constants_.end()) {
            typed.kind = HIRExpressionKind::Boolean;
            typed.literal = constant->second ? "true" : "false";
            typed.operation = typed.literal;
            program_.expressions.push_back(std::move(typed));
            return static_cast<NodeId>(program_.expressions.size() - 1);
        }
        if (const auto effect = effect_calls_.find(&source); effect != effect_calls_.end()) {
            typed.kind = HIRExpressionKind::Perform;
            typed.effect_type = intern_type(effect->second);
            typed.effect_operation = source.children.front()->value;
            for (std::size_t index = 1; index < source.children.size(); ++index) {
                const auto argument = build_expression(*source.children[index]);
                typed.arguments.push_back({ argument, program_.expressions[argument].type });
            }
            typed.id = static_cast<NodeId>(program_.expressions.size());
            program_.expressions.push_back(std::move(typed));
            return static_cast<NodeId>(program_.expressions.size() - 1);
        }
        if (source.kind == Expr::Kind::Handle) {
            for (const auto &entry : source.handlers)
                typed.handler_entries.push_back(build_expression(*entry));
            if (const auto selected = handler_selections_.find(&source);
                selected != handler_selections_.end()) {
                for (const auto &selection : selected->second) {
                    HandlerBinding binding;
                    binding.effect_type = intern_type(selection.effect);
                    binding.entry = selection.entry;
                    for (const auto &operation : selection.operations) {
                        if (const auto id = function_ids_.find(operation.handler);
                            id != function_ids_.end()) {
                            binding.operations.push_back({ operation.name, id->second });
                        }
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
            if ((source.kind == Expr::Kind::Selector
                    && (resolution.function != nullptr || resolution.variant != nullptr)))
                break;
            if (variant_declaration.has_value())
                break;
            if (source.kind == Expr::Kind::Call && index == 0
                && source.children[index]->kind == Expr::Kind::Selector) {
                children.push_back(build_expression(*source.children[index], typed.type));
            } else {
                children.push_back(build_expression(*source.children[index]));
            }
        }
        if (source.kind == Expr::Kind::Name) {
            if (resolution.function != nullptr) {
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
                    dereference.operation = "*";
                    dereference.operand = base;
                    program_.expressions.push_back(std::move(dereference));
                    base = static_cast<NodeId>(program_.expressions.size() - 1);
                }
                typed.operand = base;
                typed.declaration = resolve_selector(program_.expressions[base].type, source.value);
            }
        } else if (source.kind == Expr::Kind::Unary && !children.empty()) {
            typed.operand = children.front();
            if (source.value == "&" && source.children.front()->kind == Expr::Kind::StructLiteral)
                program_.expressions[children.front()].category = HIRValueCategory::Location;
        } else if (source.kind == Expr::Kind::Binary && children.size() == 2) {
            typed.left = children[0];
            typed.right = children[1];
        } else if (source.kind == Expr::Kind::Index && children.size() == 2) {
            typed.operand = children[0];
            typed.index = children[1];
        }
        if (source.kind == Expr::Kind::Call && !source.children.empty()) {
            const auto &callee = *source.children.front();
            const auto callee_it = resolved_expressions_.find(&callee);
            const ResolvedExpression empty_callee;
            const auto &callee_resolution
                = callee_it == resolved_expressions_.end() ? empty_callee : callee_it->second;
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
            if (callee.constructed_type.has_value()) {
                typed.kind = HIRExpressionKind::SliceConstruct;
                typed.type = intern_type(*callee.constructed_type);
                if (children.size() > 2) {
                    typed.left = children[1];
                    typed.right = children[2];
                }
            } else if (callee.kind == Expr::Kind::Name
                && (callee.value == "sizeof" || callee.value == "alignof")) {
                typed.kind = callee.value == "sizeof" ? HIRExpressionKind::TypeSize
                                                      : HIRExpressionKind::TypeAlignment;
                const auto inferred = expression_type_arguments_.find(&source);
                const auto &type_arguments = inferred == expression_type_arguments_.end()
                    ? callee.type_arguments
                    : inferred->second;
                if (type_arguments.size() == 1)
                    typed.layout_type = intern_type(type_arguments.front());
            } else if (callee.kind == Expr::Kind::Name && callee.value == "ptr_cast") {
                typed.kind = HIRExpressionKind::Convert;
                if (children.size() > 1)
                    typed.operand = children[1];
            }
            if (callee.kind == Expr::Kind::Name && !target_decl.has_value()
                && (callee.value == "panic" || callee.value == "print")) {
                const auto intrinsic
                    = callee.value == "print" ? HIRIntrinsic::Print : HIRIntrinsic::Panic;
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
                        const auto inferred = expression_type_arguments_.find(&source);
                        const auto &type_arguments = inferred == expression_type_arguments_.end()
                            ? callee.type_arguments
                            : inferred->second;
                        const auto first_type
                            = substitute_type(callee_resolution.function->parameters.front().type,
                                callee_resolution.function->type_parameters, type_arguments);
                        HIRExpression address;
                        address.id = static_cast<NodeId>(program_.expressions.size());
                        address.kind = HIRExpressionKind::AddressOf;
                        address.span = callee.children.front()->span;
                        address.type = intern_type(first_type);
                        address.operand = base;
                        program_.expressions.push_back(std::move(address));
                        base = static_cast<NodeId>(program_.expressions.size() - 1);
                    }
                    typed.arguments.push_back({ base, program_.expressions[base].type });
                }
                if (target != nullptr && target->kind == HIRDeclarationKind::Type) {
                    typed.kind = HIRExpressionKind::Convert;
                    if (children.size() > 1)
                        typed.operand = children[1];
                }
                if (target_decl.has_value()) {
                    const auto found = std::find_if(
                        function_ids_.begin(), function_ids_.end(), [&](const auto &item) {
                            return function_declarations_.at(item.first) == *target_decl;
                        });
                    if (found != function_ids_.end()) {
                        typed.resolved_call
                            = HIRCallTarget { HIRCallTarget::Kind::Function, found->second, { } };
                        const auto inferred = expression_type_arguments_.find(&source);
                        const auto &resolved_arguments
                            = inferred == expression_type_arguments_.end() ? callee.type_arguments
                                                                           : inferred->second;
                        for (const auto &argument : resolved_arguments) {
                            typed.resolved_call->type_arguments.push_back(intern_type(argument));
                        }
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
                                const auto parameter_type
                                    = substitute_type(function->second->parameters[index].type,
                                        function->second->type_parameters, resolved_arguments);
                                const auto parameter = intern_type(parameter_type);
                                typed.arguments.push_back(
                                    { children[index - inserted + 1], parameter });
                            }
                        }
                    }
                }
            }
        }
        if (typed.kind == HIRExpressionKind::ConstructStruct) {
            const auto type = std::find_if(program_.types.begin(), program_.types.end(),
                [&](const HIRType &candidate) { return candidate.id == typed.type; });
            for (std::size_t index = 0; type != program_.types.end() && index < source.names.size()
                && index < children.size();
                ++index) {
                const auto field = std::find_if(
                    type->fields.begin(), type->fields.end(), [&](const HIRField &candidate) {
                        return candidate.name == source.names[index];
                    });
                if (field != type->fields.end())
                    typed.field_values.emplace_back(field->declaration, children[index]);
            }
        }
        typed.id = static_cast<NodeId>(program_.expressions.size());
        program_.expressions.push_back(std::move(typed));
        const auto source_id = static_cast<NodeId>(program_.expressions.size() - 1);
        return source_id;
    }

    std::optional<DeclarationId> resolve_name(const std::string &name) const
    {
        for (auto scope = scopes_.rbegin(); scope != scopes_.rend(); ++scope) {
            const auto found = scope->find(name);
            if (found != scope->end()) {
                return found->second;
            }
        }
        if (const auto found = functions_by_name_.find(name); found != functions_by_name_.end()) {
            return found->second;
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

    std::optional<DeclarationId> resolve_selector(TypeId base_type, const std::string &name) const
    {
        if (base_type >= program_.types.size()) {
            return std::nullopt;
        }
        if (program_.types[base_type].expression.kind == TypeExpr::Kind::Slice) {
            const auto &fields = program_.types[base_type].fields;
            const auto field = std::find_if(fields.begin(), fields.end(),
                [&](const HIRField &candidate) { return candidate.name == name; });
            if (field != fields.end())
                return field->declaration;
            return std::nullopt;
        }
        auto type = program_.types[base_type].expression;
        for (std::size_t depth = 0; depth < program_.types.size(); ++depth) {
            const auto alias = types_by_name_.find(type.name);
            if (alias == types_by_name_.end())
                break;
            const auto alias_type = program_.declarations[alias->second].type;
            const auto &record = program_.types[alias_type];
            if (record.declaration_kind != TypeDecl::Kind::Alias || !record.underlying.has_value())
                break;
            type = program_.types[*record.underlying].expression;
        }
        const auto typed_type = std::find_if(
            program_.types.begin(), program_.types.end(), [&](const HIRType &candidate) {
                return candidate.expression.kind == TypeExpr::Kind::Named
                    && (type.declaration != nullptr
                            ? candidate.expression.declaration == type.declaration
                            : candidate.expression.name == type.name);
            });
        if (typed_type != program_.types.end()) {
            const auto field = std::find_if(typed_type->fields.begin(), typed_type->fields.end(),
                [&](const HIRField &candidate) { return candidate.name == name; });
            if (field != typed_type->fields.end()) {
                return field->declaration;
            }
            const auto variant
                = std::find_if(typed_type->variants.begin(), typed_type->variants.end(),
                    [&](const HIRVariant &candidate) { return candidate.name == name; });
            if (variant != typed_type->variants.end()) {
                return variant->declaration;
            }
        }
        const auto method = methods_by_name_.find(type.name + "." + name);
        return method == methods_by_name_.end() ? std::nullopt
                                                : std::optional<DeclarationId> { method->second };
    }

    std::optional<TypeId> variant_payload_type(const TypeExpr &type, const std::string &name)
    {
        auto found = std::find_if(
            program_.types.begin(), program_.types.end(), [&](const HIRType &candidate) {
                return candidate.expression.kind == TypeExpr::Kind::Named
                    && (type.declaration != nullptr
                            ? candidate.expression.declaration == type.declaration
                            : candidate.expression.name == type.name);
            });
        if (!type.arguments.empty()) {
            const auto generic = std::find_if(
                program_.types.begin(), program_.types.end(), [&](const HIRType &candidate) {
                    return candidate.expression.kind == TypeExpr::Kind::Named
                        && (type.declaration != nullptr
                                ? candidate.expression.declaration == type.declaration
                                : candidate.expression.name == type.name)
                        && candidate.parameters.size() == type.arguments.size();
                });
            if (generic != program_.types.end())
                found = generic;
        }
        if (found == program_.types.end()) {
            return std::nullopt;
        }
        const auto variant = std::find_if(found->variants.begin(), found->variants.end(),
            [&](const HIRVariant &candidate) { return candidate.name == name; });
        if (variant == found->variants.end() || !variant->payload.has_value()) {
            return variant == found->variants.end() ? std::nullopt : std::optional<TypeId> { };
        }
        if (type.arguments.empty() || found->parameters.empty())
            return variant->payload;
        const auto payload_expression = program_.types[*variant->payload].expression;
        const auto instantiated
            = substitute_type(payload_expression, found->parameters, type.arguments);
        return intern_type(instantiated);
    }

    [[nodiscard]] DeclarationId resolve_variant(const TypeExpr &type, const std::string &name) const
    {
        const auto found = std::find_if(
            program_.types.begin(), program_.types.end(), [&](const HIRType &candidate) {
                return candidate.expression.kind == TypeExpr::Kind::Named
                    && (type.declaration != nullptr
                            ? candidate.expression.declaration == type.declaration
                            : candidate.expression.name == type.name);
            });
        if (found != program_.types.end()) {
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

HIRProgram make_hir_program(const std::vector<SourceFile> &files,
    const std::unordered_map<const Expr *, TypeExpr> &expression_types,
    const std::unordered_map<const Expr *, std::string> &integer_constants,
    const std::unordered_map<const Expr *, bool> &boolean_constants,
    const std::unordered_map<const Expr *, HIRValueCategory> &expression_categories,
    const std::unordered_map<const Expr *, std::vector<TypeExpr>> &expression_type_arguments,
    const std::unordered_map<const Expr *, ResolvedExpression> &resolved_expressions,
    const std::unordered_map<const EnumPattern *, const VariantDecl *> &resolved_patterns,
    const std::unordered_map<const TypeExpr *, const TypeDecl *> &resolved_type_references,
    const std::unordered_map<const Expr *, TypeExpr> &effect_calls,
    const std::unordered_map<const Expr *, std::vector<ResolvedHandlerSelection>>
        &handler_selections)
{
    return HIRBuilder(files, expression_types, integer_constants, boolean_constants,
        expression_categories, expression_type_arguments, resolved_expressions, resolved_patterns,
        resolved_type_references, effect_calls, handler_selections)
        .build();
}

HIRVerificationResult verify_hir(const HIRProgram &program)
{
    HIRVerificationResult result;
    const auto fail
        = [&](std::string message) { result.diagnostics.push_back(std::move(message)); };
    const auto type_exists = [&](TypeId id) { return id < program.types.size(); };
    const auto declaration_exists = [&](DeclarationId id) {
        return std::any_of(program.declarations.begin(), program.declarations.end(),
            [id](const HIRDeclaration &item) { return item.id == id; });
    };
    const auto function_exists = [&](FunctionId id) {
        return std::any_of(program.functions.begin(), program.functions.end(),
            [id](const HIRFunction &item) { return item.id == id; });
    };
    for (const auto &type : program.types) {
        if (type.id >= program.types.size())
            fail("HIR type identifier is out of range");
        if (type.parameter_constraints.size() != type.parameters.size())
            fail("HIR type has inconsistent generic parameter metadata");
        std::unordered_set<std::string> type_parameters;
        for (const auto &parameter : type.parameters)
            if (!type_parameters.insert(parameter).second)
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
    for (const auto &declaration : program.declarations) {
        if (!type_exists(declaration.type))
            fail("HIR declaration has an invalid type");
        if (declaration.parent.has_value() && !declaration_exists(*declaration.parent)) {
            fail("HIR declaration has an invalid parent");
        }
    }
    for (const auto &expression : program.expressions) {
        if (expression.kind == HIRExpressionKind::Handle) {
            if (expression.handler_entries.empty())
                fail("HIR handle has no handler entries");
            for (const auto entry : expression.handler_entries)
                if (entry >= program.expressions.size())
                    fail("HIR handle has an invalid handler entry");
            for (const auto &binding : expression.handler_bindings) {
                if (!type_exists(binding.effect_type)
                    || binding.entry >= expression.handler_entries.size()
                    || binding.operations.empty())
                    fail("HIR handle has an invalid effect binding");
                for (const auto &operation : binding.operations)
                    if (!function_exists(operation.function))
                        fail("HIR handle refers to an invalid handler function");
            }
            for (const auto statement : expression.body)
                if (statement >= program.statements.size())
                    fail("HIR handle has an invalid body statement");
        }
        if (expression.kind == HIRExpressionKind::Resume && expression.operand.has_value()
            && *expression.operand >= program.expressions.size())
            fail("HIR resume has an invalid argument");
        if (!type_exists(expression.type))
            fail("HIR expression has an invalid type");
        if (expression.location.has_value()) {
            const auto &path = *expression.location;
            if (!type_exists(path.root_type) || !type_exists(path.result_type)
                || path.result_type != expression.type) {
                fail("HIR location path type does not match its expression at expression "
                    + std::to_string(expression.id) + " (path=" + std::to_string(path.result_type)
                    + ", expr=" + std::to_string(expression.type) + ")");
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
                if (!declaration_exists(projection.declaration)) {
                    fail("HIR location path has an invalid projection");
                }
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
        if (expression.resolved_call.has_value()
            && !function_exists(expression.resolved_call->function)) {
            fail("HIR call has an invalid target");
        }
        if (expression.kind == HIRExpressionKind::Call && expression.resolved_call.has_value()) {
            const auto function = std::find_if(
                program.functions.begin(), program.functions.end(), [&](const HIRFunction &item) {
                    return item.id == expression.resolved_call->function;
                });
            if (function != program.functions.end()) {
                const auto &type_arguments = expression.resolved_call->type_arguments;
                if (type_arguments.size() != function->type_parameters.size())
                    fail("HIR call has an incomplete generic type-argument list");
                for (const auto type_argument : type_arguments)
                    if (!type_exists(type_argument))
                        fail("HIR call has an invalid generic type argument");
                if (expression.arguments.size() != function->parameters.size()) {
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
                || program.expressions[expression.operand.value()].category
                    != HIRValueCategory::Location)) {
            fail("HIR location operation operand is not a Location expression");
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
    for (const auto &function : program.functions) {
        if (!declaration_exists(function.declaration) || !type_exists(function.return_type)) {
            fail("HIR function has an invalid declaration or return type");
        }
        if (function.type_parameter_constraints.size() != function.type_parameters.size())
            fail("HIR function has inconsistent generic parameter metadata");
        std::unordered_set<std::string> type_parameters;
        for (const auto &parameter : function.type_parameters)
            if (!type_parameters.insert(parameter).second)
                fail("HIR function has duplicate generic parameters");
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

TypeId intern_type(HIRProgram &program, const TypeExpr &type)
{
    const auto same = [](const TypeExpr &left, const TypeExpr &right, const auto &self) -> bool {
        if (left.kind != right.kind || left.arguments.size() != right.arguments.size()) {
            return false;
        }
        if (left.name != right.name || left.declaration != right.declaration
            || left.effect_declaration != right.effect_declaration) {
            return false;
        }
        for (std::size_t index = 0; index < left.arguments.size(); ++index) {
            if (!self(left.arguments[index], right.arguments[index], self)) {
                return false;
            }
        }
        return true;
    };
    const auto found = std::find_if(program.types.begin(), program.types.end(),
        [&](const auto &item) { return same(item.expression, type, same); });
    if (found != program.types.end()) {
        return found->id;
    }
    const auto id = static_cast<TypeId>(program.types.size());
    program.types.push_back({ .id = id, .expression = type });
    return id;
}

MirProgram MirBuilder::lower(const VerifiedHIR &verified) const
{
    const auto &program = verified.program();
    MirProgram result;
    result.types.reserve(program.types.size());
    for (const auto &source : program.types) {
        MirType type;
        type.id = source.id;
        type.expression = source.expression;
        type.declaration = source.declaration;
        type.parameters = source.parameters;
        type.parameter_constraints = source.parameter_constraints;
        type.underlying = source.underlying;
        type.layout = source.layout;
        type.declaration_kind = source.declaration_kind;
        type.span = source.span;
        for (const auto &method : source.interface_methods) {
            type.interface_methods.push_back({ method.name, method.parameter_types, method.variadic,
                method.return_type, method.span });
        }
        type.embedded_interfaces = source.embedded_interfaces;
        for (const auto &field : source.fields) {
            type.fields.push_back(
                { field.declaration, field.name, field.type, field.is_private, field.span });
        }
        for (const auto &variant : source.variants) {
            type.variants.push_back(
                { variant.declaration, variant.name, variant.payload, variant.span });
        }
        result.types.push_back(std::move(type));
    }
    result.declarations.reserve(program.declarations.size());
    for (const auto &source : program.declarations) {
        result.declarations.push_back({ source.id, static_cast<MirDeclarationKind>(source.kind),
            source.name, source.file_index, source.parent, source.type, source.span });
    }
    for (const auto &function : program.functions) {
        auto lowered = FunctionLowerer(program, function).lower();
        lowered.type_parameters = function.type_parameters;
        lowered.type_parameter_constraints = function.type_parameter_constraints;
        const auto materialize = [&](SlotId base_id, TypeId type_id, const auto &self,
                                     std::unordered_set<TypeId> &visiting) -> void {
            if (type_id >= result.types.size() || !visiting.insert(type_id).second)
                return;
            const auto type = result.types[type_id];
            if (type.underlying.has_value()) {
                self(base_id, *type.underlying, self, visiting);
                return;
            }
            if (type.declaration_kind != TypeDecl::Kind::Struct)
                return;
            for (const auto &field : type.fields) {
                const auto base = lowered.slots[base_id];
                auto projections = base.projections;
                projections.push_back(
                    { LocationProjection::Kind::Field, field.declaration, std::nullopt });
                auto found = std::find_if(
                    lowered.slots.begin(), lowered.slots.end(), [&](const MirSlot &candidate) {
                        return candidate.root_kind == base.root_kind
                            && candidate.root_declaration == base.root_declaration
                            && candidate.projections.size() == projections.size()
                            && std::equal(candidate.projections.begin(),
                                candidate.projections.end(), projections.begin(),
                                [](const LocationProjection &left,
                                    const LocationProjection &right) {
                                    return left.kind == right.kind
                                        && left.declaration == right.declaration;
                                });
                    });
                SlotId field_slot;
                if (found == lowered.slots.end()) {
                    field_slot = static_cast<SlotId>(lowered.slots.size());
                    lowered.slots.push_back({
                        .id = field_slot,
                        .root_kind = base.root_kind,
                        .root_declaration = base.root_declaration,
                        .type = field.type,
                        .projections = std::move(projections),
                        .scope_depth = base.scope_depth,
                        .pointer_value = base.pointer_value,
                        .span = field.span,
                    });
                } else {
                    field_slot = found->id;
                }
                auto nested = visiting;
                self(field_slot, field.type, self, nested);
            }
        };
        const auto root_count = lowered.slots.size();
        for (SlotId slot = 0; slot < root_count; ++slot) {
            std::unordered_set<TypeId> visiting;
            materialize(slot, lowered.slots[slot].type, materialize, visiting);
        }
        result.functions.push_back(std::move(lowered));
    }
    return result;
}

void analyze_mir_continuations(MirProgram &program)
{
    std::unordered_set<FunctionId> suspending_functions;
    for (const auto &function : program.functions)
        for (const auto &block : function.blocks)
            for (const auto &instruction : block.instructions)
                if (instruction.opcode == MirOpcode::Perform
                    || instruction.opcode == MirOpcode::Resume)
                    suspending_functions.insert(function.id);
    bool functions_changed = true;
    while (functions_changed) {
        functions_changed = false;
        for (const auto &function : program.functions) {
            if (suspending_functions.contains(function.id))
                continue;
            for (const auto &block : function.blocks)
                for (const auto &instruction : block.instructions)
                    if (instruction.opcode == MirOpcode::Call && instruction.callee.has_value()
                        && suspending_functions.contains(*instruction.callee))
                        functions_changed |= suspending_functions.insert(function.id).second;
        }
    }
    for (auto &function : program.functions) {
        function.has_continuation = suspending_functions.contains(function.id);
        function.continuation_points.clear();
        const auto may_suspend = [&](const MirInstruction &instruction) {
            if (instruction.opcode == MirOpcode::Perform || instruction.opcode == MirOpcode::Resume
                || (instruction.opcode == MirOpcode::HandleEnd
                    && suspending_functions.contains(function.id)))
                return true;
            return instruction.opcode == MirOpcode::Call && instruction.callee.has_value()
                && suspending_functions.contains(*instruction.callee);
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
        std::unordered_map<BlockId, std::vector<BlockId>> predecessors;
        std::unordered_set<BlockId> all_blocks;
        for (const auto &block : function.blocks) {
            all_blocks.insert(block.id);
            if (block.terminator.has_value())
                for (const auto &edge : block.terminator->successors)
                    predecessors[edge.target].push_back(block.id);
        }
        std::unordered_map<BlockId, std::unordered_set<BlockId>> dominators;
        for (const auto &block : function.blocks)
            dominators.emplace(
                block.id, block.id == 0 ? std::unordered_set<BlockId> { 0 } : all_blocks);
        bool changed = true;
        while (changed) {
            changed = false;
            for (const auto &block : function.blocks) {
                if (block.id == 0 || predecessors[block.id].empty())
                    continue;
                auto next = dominators.at(predecessors.at(block.id).front());
                for (std::size_t i = 1; i < predecessors.at(block.id).size(); ++i) {
                    const auto &previous = dominators.at(predecessors.at(block.id)[i]);
                    std::erase_if(next, [&](BlockId id) { return !previous.contains(id); });
                }
                next.insert(block.id);
                if (next != dominators.at(block.id)) {
                    dominators[block.id] = std::move(next);
                    changed = true;
                }
            }
        }
        const auto reachable_after = [&](BlockId origin) {
            std::unordered_set<BlockId> reachable;
            std::vector<BlockId> pending;
            const auto *block = blocks.at(origin);
            if (block->terminator.has_value())
                for (const auto &edge : block->terminator->successors)
                    pending.push_back(edge.target);
            while (!pending.empty()) {
                const auto id = pending.back();
                pending.pop_back();
                if (!reachable.insert(id).second)
                    continue;
                const auto found = blocks.find(id);
                if (found == blocks.end() || !found->second->terminator.has_value())
                    continue;
                for (const auto &edge : found->second->terminator->successors)
                    pending.push_back(edge.target);
            }
            return reachable;
        };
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
                for (const auto id : reachable_after(block.id))
                    collect(*blocks.at(id), 0);

                MirContinuationPoint point;
                point.instruction = suspension.id;
                point.resume_block = resume_blocks.at(suspension.id);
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
                    if (!dominators.at(block.id).contains(definition->second.first))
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
                for (const auto slot : slots_after)
                    if (slot < function.slots.size())
                        point.live_slots.push_back(slot);
                std::sort(point.live_slots.begin(), point.live_slots.end());
                for (const auto slot : point.live_slots)
                    point.slot_types.push_back(function.slots[slot].type);
                function.continuation_points.push_back(std::move(point));
            }
        }
    }
}

MirVerificationResult MirVerifier::verify(const MirProgram &program) const
{
    MirVerificationResult result;
    std::unordered_set<FunctionId> function_ids;
    const auto diagnose
        = [&](FunctionId function, BlockId block, SourceSpan span, std::string message) {
              result.diagnostics.push_back({ function, block, span, std::move(message) });
          };
    const auto block_by_id = [](const MirFunction &function, BlockId id) -> const MirBlock * {
        const auto found = std::find_if(function.blocks.begin(), function.blocks.end(),
            [id](const MirBlock &block) { return block.id == id; });
        return found == function.blocks.end() ? nullptr : &*found;
    };
    for (const auto &function : program.functions) {
        if (!function_ids.insert(function.id).second) {
            diagnose(function.id, 0, { }, "duplicate MIR function identifier");
        }
    }
    for (const auto &function : program.functions) {
        if (function.external_symbol.has_value())
            continue;
        std::unordered_set<BlockId> block_ids;
        std::unordered_set<EdgeId> edge_ids;
        std::unordered_set<NodeId> instruction_ids;
        std::unordered_set<SlotId> slot_ids;
        std::unordered_set<ValueId> value_ids;
        std::unordered_map<ValueId, TypeId> value_types;
        std::unordered_map<ValueId, std::pair<BlockId, std::size_t>> value_definitions;
        std::unordered_map<BlockId, std::size_t> block_indices;
        std::unordered_map<BlockId, std::vector<BlockId>> predecessors;

        for (const auto effect : function.effect_bounds)
            if (effect >= program.types.size())
                diagnose(function.id, 0, { }, "MIR function has an unknown effect bound");

        for (std::size_t index = 0; index < function.blocks.size(); ++index) {
            block_indices.emplace(function.blocks[index].id, index);
        }
        if (!block_indices.contains(0))
            diagnose(function.id, 0, { }, "MIR function has no entry block");
        for (std::size_t index = 0; index < function.slots.size(); ++index) {
            const auto &slot = function.slots[index];
            if (!slot_ids.insert(slot.id).second) {
                diagnose(function.id, 0, slot.span, "duplicate MIR slot identifier");
            }
            if (slot.id != index)
                diagnose(
                    function.id, 0, slot.span, "MIR slot identifiers must be dense and ordered");
            if (slot.type >= program.types.size()) {
                diagnose(function.id, 0, slot.span, "MIR slot has an unknown type");
            }
        }
        for (const auto &block : function.blocks) {
            for (const auto &parameter : block.parameters) {
                if (parameter.type >= program.types.size()) {
                    diagnose(function.id, block.id, { }, "MIR block parameter has an unknown type");
                }
                if (!value_ids.insert(parameter.value).second) {
                    diagnose(function.id, block.id, { }, "duplicate MIR value definition");
                } else {
                    value_definitions.emplace(parameter.value,
                        std::pair { block.id, std::numeric_limits<std::size_t>::max() });
                    value_types.emplace(parameter.value, parameter.type);
                }
            }
            if (!block_ids.insert(block.id).second) {
                diagnose(function.id, block.id, { }, "duplicate MIR block identifier");
            }
            if (!block.terminator.has_value()) {
                diagnose(function.id, block.id, { }, "MIR block has no terminator");
            }
            for (std::size_t instruction_index = 0; instruction_index < block.instructions.size();
                ++instruction_index) {
                const auto &instruction = block.instructions[instruction_index];
                if (!instruction_ids.insert(instruction.id).second) {
                    diagnose(function.id, block.id, instruction.span,
                        "duplicate MIR instruction identifier");
                }
                if (instruction.type >= program.types.size()) {
                    diagnose(function.id, block.id, instruction.span,
                        "MIR instruction has an unknown type");
                }
                for (const auto slot : instruction.slots) {
                    if (!slot_ids.contains(slot) || slot >= function.slots.size()) {
                        diagnose(function.id, block.id, instruction.span,
                            "MIR instruction refers to an unknown Slot");
                    }
                }
                if (instruction.destination.has_value()
                    && (!slot_ids.contains(*instruction.destination)
                        || *instruction.destination >= function.slots.size())) {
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
                        || *instruction.print_type >= program.types.size()
                        || instruction.slots.size() + instruction.operands.size() != 1)) {
                    diagnose(function.id, block.id, instruction.span,
                        "MIR print requires one typed source");
                }
                if (instruction.opcode == MirOpcode::HandleBegin) {
                    for (const auto &binding : instruction.handler_bindings) {
                        if (binding.effect_type >= program.types.size()
                            || binding.entry >= instruction.operands.size()
                            || binding.operations.empty())
                            diagnose(function.id, block.id, instruction.span,
                                "MIR handle has an invalid effect binding");
                        for (const auto &operation : binding.operations)
                            if (!function_ids.contains(operation.function))
                                diagnose(function.id, block.id, instruction.span,
                                    "MIR handle refers to an unknown handler function");
                    }
                }
                if (instruction.result.has_value()) {
                    if (!value_ids.insert(*instruction.result).second) {
                        diagnose(function.id, block.id, instruction.span,
                            "duplicate MIR value definition");
                    } else {
                        value_definitions.emplace(
                            *instruction.result, std::pair { block.id, instruction_index });
                        value_types.emplace(*instruction.result, instruction.type);
                    }
                }
            }
        }

        const auto slot_type = [&](SlotId id) -> std::optional<TypeId> {
            if (id >= function.slots.size())
                return std::nullopt;
            return function.slots[id].type;
        };
        const auto value_type = [&](ValueId id) -> std::optional<TypeId> {
            const auto found = value_types.find(id);
            return found == value_types.end() ? std::nullopt
                                              : std::optional<TypeId> { found->second };
        };
        const auto type_name = [](const TypeExpr &expression, const auto &self) -> std::string {
            switch (expression.kind) {
            case TypeExpr::Kind::Pointer: {
                if (!expression.name.empty()) {
                    std::string result = "*" + expression.name;
                    if (!expression.arguments.empty()) {
                        result += '[';
                        for (std::size_t index = 0; index < expression.arguments.size(); ++index) {
                            if (index != 0)
                                result += ", ";
                            result += self(expression.arguments[index], self);
                        }
                        result += ']';
                    }
                    return result;
                }
                return expression.arguments.size() == 1
                    ? "*" + self(expression.arguments.front(), self)
                    : "*<unknown>";
            }
            case TypeExpr::Kind::Slice:
                return expression.arguments.size() == 1
                    ? "[]" + self(expression.arguments.front(), self)
                    : "[]<unknown>";
            case TypeExpr::Kind::Unit:
                return "()";
            case TypeExpr::Kind::Never:
                return "Never";
            case TypeExpr::Kind::Named:
                break;
            }
            std::string result = expression.name;
            if (!expression.arguments.empty()) {
                result += '[';
                for (std::size_t index = 0; index < expression.arguments.size(); ++index) {
                    if (index != 0)
                        result += ", ";
                    result += self(expression.arguments[index], self);
                }
                result += ']';
            }
            return result;
        };
        const auto type_declaration
            = [&](const TypeExpr &expression) -> std::optional<DeclarationId> {
            if (expression.kind != TypeExpr::Kind::Named)
                return std::nullopt;
            const auto exact = std::find_if(
                program.types.begin(), program.types.end(), [&](const MirType &candidate) {
                    return candidate.expression.kind == TypeExpr::Kind::Named
                        && expression.declaration != nullptr
                        && candidate.expression.declaration == expression.declaration;
                });
            if (exact != program.types.end() && exact->declaration != 0)
                return exact->declaration;
            std::optional<DeclarationId> match;
            for (const auto &candidate : program.types) {
                if (candidate.expression.kind != TypeExpr::Kind::Named
                    || candidate.expression.name != expression.name || candidate.declaration == 0)
                    continue;
                if (match.has_value() && *match != candidate.declaration)
                    return std::nullopt;
                match = candidate.declaration;
            }
            return match;
        };
        const auto equivalent_expression
            = [&](const TypeExpr &left, const TypeExpr &right, const auto &self) -> bool {
            if (left.kind != right.kind || left.arguments.size() != right.arguments.size())
                return false;
            if (left.kind == TypeExpr::Kind::Named) {
                const auto left_declaration = type_declaration(left);
                const auto right_declaration = type_declaration(right);
                if (left_declaration.has_value() && right_declaration.has_value()) {
                    if (left_declaration != right_declaration)
                        return false;
                } else if (left.declaration != nullptr || right.declaration != nullptr) {
                    if (left.declaration != right.declaration)
                        return false;
                } else if (left.name != right.name) {
                    return false;
                }
            } else if (left.name != right.name) {
                return false;
            }
            if (left.effect_declaration != right.effect_declaration)
                return false;
            for (std::size_t index = 0; index < left.arguments.size(); ++index) {
                if (!self(left.arguments[index], right.arguments[index], self))
                    return false;
            }
            return true;
        };
        const auto types_match = [&](TypeId left, TypeId right) {
            if (left >= program.types.size() || right >= program.types.size())
                return false;
            const auto &left_type = program.types[left];
            const auto &right_type = program.types[right];
            if (left_type.expression.kind == TypeExpr::Kind::Named
                && right_type.expression.kind == TypeExpr::Kind::Named && left_type.declaration != 0
                && right_type.declaration != 0) {
                if (left_type.declaration != right_type.declaration
                    || left_type.expression.arguments.size()
                        != right_type.expression.arguments.size())
                    return false;
                for (std::size_t index = 0; index < left_type.expression.arguments.size();
                    ++index) {
                    if (!equivalent_expression(left_type.expression.arguments[index],
                            right_type.expression.arguments[index], equivalent_expression))
                        return false;
                }
                return true;
            }
            return equivalent_expression(
                left_type.expression, right_type.expression, equivalent_expression);
        };
        const auto substitute_generic
            = [&](const TypeExpr &type, const MirFunction &callee,
                  const std::vector<TypeId> &arguments, const auto &self) -> TypeExpr {
            const auto found = std::find(
                callee.type_parameters.begin(), callee.type_parameters.end(), type.name);
            if (found != callee.type_parameters.end()) {
                const auto index = static_cast<std::size_t>(found - callee.type_parameters.begin());
                if (index < arguments.size() && arguments[index] < program.types.size()) {
                    auto replacement = program.types[arguments[index]].expression;
                    if (type.kind == TypeExpr::Kind::Named)
                        return replacement;
                    auto wrapped = type;
                    wrapped.name = replacement.name;
                    wrapped.arguments = replacement.arguments;
                    return wrapped;
                }
            }
            auto result = type;
            for (auto &argument : result.arguments)
                argument = self(argument, callee, arguments, self);
            return result;
        };
        const auto validate_value_type
            = [&](FunctionId owner, BlockId block, SourceSpan span, ValueId value, TypeId expected,
                  std::string_view context) {
                  const auto actual = value_type(value);
                  if (actual.has_value() && !types_match(*actual, expected)) {
                      diagnose(owner, block, span,
                          "MIR " + std::string(context) + " has type `"
                              + type_name(program.types[*actual].expression, type_name)
                              + "` but requires `"
                              + type_name(program.types[expected].expression, type_name) + "`");
                  }
              };
        for (const auto &block : function.blocks) {
            for (const auto &instruction : block.instructions) {
                if (instruction.opcode == MirOpcode::Print && instruction.print_type.has_value()
                    && *instruction.print_type < program.types.size()) {
                    const auto actual = !instruction.slots.empty()
                        ? slot_type(instruction.slots.front())
                        : !instruction.operands.empty() ? value_type(instruction.operands.front())
                                                        : std::nullopt;
                    if (actual.has_value() && !types_match(*actual, *instruction.print_type)) {
                        diagnose(function.id, block.id, instruction.span,
                            "MIR print source type does not match its format type");
                    }
                }
                if (instruction.destination.has_value()) {
                    const auto destination_type = slot_type(*instruction.destination);
                    if (destination_type.has_value()
                        && (instruction.opcode == MirOpcode::Initialize
                            || instruction.opcode == MirOpcode::Assign
                            || instruction.opcode == MirOpcode::WriteField
                            || instruction.opcode == MirOpcode::PointerWrite)
                        && *destination_type != instruction.type) {
                        diagnose(function.id, block.id, instruction.span,
                            "MIR write destination type does not match instruction type");
                    }
                }
                if (instruction.opcode == MirOpcode::ConstructStruct
                    && instruction.type < program.types.size()
                    && program.types[instruction.type].declaration_kind == TypeDecl::Kind::Struct) {
                    const auto &fields = program.types[instruction.type].fields;
                    if (instruction.members.size() == instruction.operands.size()) {
                        for (std::size_t index = 0; index < instruction.members.size(); ++index) {
                            const auto field = std::find_if(
                                fields.begin(), fields.end(), [&](const MirField &candidate) {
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
                if (instruction.opcode == MirOpcode::ConstructEnum
                    && instruction.variant.has_value() && !instruction.operands.empty()
                    && instruction.type < program.types.size()) {
                    const auto &enum_type = program.types[instruction.type];
                    const auto item = std::find_if(enum_type.variants.begin(),
                        enum_type.variants.end(), [&](const MirVariant &candidate) {
                            return candidate.declaration == *instruction.variant;
                        });
                    if (item != enum_type.variants.end() && item->payload.has_value()) {
                        validate_value_type(function.id, block.id, instruction.span,
                            instruction.operands.front(), *item->payload, "enum payload");
                    }
                }
                if ((instruction.opcode == MirOpcode::Initialize
                        || instruction.opcode == MirOpcode::Assign
                        || instruction.opcode == MirOpcode::WriteField)
                    && !instruction.operands.empty() && instruction.destination.has_value()) {
                    const auto destination_type = slot_type(*instruction.destination);
                    if (destination_type.has_value()) {
                        validate_value_type(function.id, block.id, instruction.span,
                            instruction.operands.back(), *destination_type, "assignment operand");
                    }
                }
                if (instruction.opcode == MirOpcode::Call && instruction.callee.has_value()) {
                    const auto callee = std::find_if(program.functions.begin(),
                        program.functions.end(), [&](const MirFunction &candidate) {
                            return candidate.id == *instruction.callee;
                        });
                    if (callee != program.functions.end()) {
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
                                const auto expected = callee->type_parameters.empty()
                                    ? program.types[*parameter_type].expression
                                    : substitute_generic(program.types[*parameter_type].expression,
                                          *callee, instruction.type_arguments, substitute_generic);
                                const auto actual = value_type(instruction.operands[index]);
                                const bool matches = actual.has_value()
                                    && (callee->type_parameters.empty()
                                            ? types_match(*actual, *parameter_type)
                                            : equivalent_expression(
                                                  program.types[*actual].expression, expected,
                                                  equivalent_expression));
                                if (actual.has_value() && !matches) {
                                    diagnose(function.id, block.id, instruction.span,
                                        "MIR call argument type does not match instantiated callee "
                                        "`" + callee->name
                                            + "` parameter " + std::to_string(index) + " (actual `"
                                            + type_name(
                                                program.types[*actual].expression, type_name)
                                            + "`, expected `" + expected.name + "`, type arguments "
                                            + std::to_string(instruction.type_arguments.size())
                                            + ")");
                                }
                            }
                        }
                        const auto expected_return = callee->type_parameters.empty()
                            ? program.types[callee->return_type].expression
                            : substitute_generic(program.types[callee->return_type].expression,
                                  *callee, instruction.type_arguments, substitute_generic);
                        const bool return_matches = instruction.type < program.types.size()
                            && (callee->type_parameters.empty()
                                    ? types_match(instruction.type, callee->return_type)
                                    : equivalent_expression(
                                          program.types[instruction.type].expression,
                                          expected_return, equivalent_expression));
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
            const auto is_bool_type = [&](TypeId type) {
                return type < program.types.size() && program.types[type].layout.has_value()
                    && program.types[type].layout->scalar_boolean;
            };
            for (const auto operand : terminator.operands) {
                if (!value_ids.contains(operand)) {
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
                } else if (const auto found = value_types.find(terminator.operands.front());
                    found != value_types.end() && !is_bool_type(found->second)) {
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
            case MirTerminatorKind::Return:
                if (terminator.operands.size() > 1) {
                    diagnose(function.id, block.id, terminator.span,
                        "MIR return must have at most one operand");
                }
                if (function.is_handler)
                    break;
                if (function.return_type < program.types.size()
                    && program.types[function.return_type].expression.kind
                        != TypeExpr::Kind::Unit) {
                    if (terminator.operands.empty()) {
                        diagnose(function.id, block.id, terminator.span,
                            "MIR return is missing a value");
                    } else {
                        validate_value_type(function.id, block.id, terminator.span,
                            terminator.operands.front(), function.return_type, "return operand");
                    }
                } else if (!terminator.operands.empty()) {
                    validate_value_type(function.id, block.id, terminator.span,
                        terminator.operands.front(), function.return_type, "unit return operand");
                }
                break;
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
                if (!block_ids.contains(edge.target)) {
                    diagnose(function.id, block.id, edge.span, "MIR edge targets an unknown block");
                } else {
                    predecessors[edge.target].push_back(block.id);
                    const auto *target = block_by_id(function, edge.target);
                    if (target != nullptr && edge.arguments.size() != target->parameters.size()) {
                        diagnose(function.id, block.id, edge.span,
                            "MIR edge argument count does not match block parameters");
                    } else if (target != nullptr) {
                        for (std::size_t argument = 0; argument < edge.arguments.size();
                            ++argument) {
                            const auto found = value_types.find(edge.arguments[argument]);
                            if (found != value_types.end()
                                && found->second != target->parameters[argument].type) {
                                diagnose(function.id, block.id, edge.span,
                                    "MIR edge argument type does not match its block parameter");
                            }
                        }
                    }
                }
            }

            const bool terminal = terminator.kind == MirTerminatorKind::Return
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
                std::unordered_set<DeclarationId> variants;
                for (const auto &edge : terminator.successors) {
                    if (edge.kind != MirEdgeKind::Variant || !edge.variant.has_value()
                        || !variants.insert(*edge.variant).second) {
                        diagnose(function.id, block.id, edge.span,
                            "MIR switch has an invalid or duplicate variant edge");
                    }
                }
            }
            if (terminator.kind == MirTerminatorKind::Panic && !terminator.successors.empty()) {
                diagnose(
                    function.id, block.id, terminator.span, "MIR panic cannot have successors");
            }
        }

        std::vector<std::unordered_set<BlockId>> dominators(function.blocks.size());
        std::unordered_set<BlockId> all_blocks;
        for (const auto &block : function.blocks)
            all_blocks.insert(block.id);
        std::unordered_set<BlockId> reachable;
        std::vector<BlockId> pending { 0 };
        while (!pending.empty()) {
            const auto id = pending.back();
            pending.pop_back();
            if (!reachable.insert(id).second)
                continue;
            const auto *block = block_by_id(function, id);
            if (block == nullptr || !block->terminator.has_value())
                continue;
            for (const auto &edge : block->terminator->successors)
                pending.push_back(edge.target);
        }
        for (std::size_t i = 0; i < function.blocks.size(); ++i) {
            const auto id = function.blocks[i].id;
            dominators[i] = id == 0 || !reachable.contains(id) ? std::unordered_set<BlockId> { id }
                                                               : all_blocks;
        }
        bool dom_changed = true;
        while (dom_changed) {
            dom_changed = false;
            for (std::size_t i = 0; i < function.blocks.size(); ++i) {
                const auto id = function.blocks[i].id;
                if (id == 0 || !reachable.contains(id))
                    continue;
                std::unordered_set<BlockId> next = all_blocks;
                const auto pred = predecessors.find(id);
                if (pred == predecessors.end() || pred->second.empty())
                    next.clear();
                else {
                    for (const auto predecessor : pred->second) {
                        const auto pred_index = block_indices.find(predecessor);
                        if (pred_index == block_indices.end())
                            continue;
                        std::unordered_set<BlockId> intersection;
                        for (const auto value : next) {
                            if (dominators[pred_index->second].contains(value)) {
                                intersection.insert(value);
                            }
                        }
                        next = std::move(intersection);
                    }
                }
                next.insert(id);
                if (next != dominators[i]) {
                    dominators[i] = std::move(next);
                    dom_changed = true;
                }
            }
        }

        const auto check_use = [&](ValueId value, BlockId use_block, std::size_t use_index,
                                   SourceSpan span) {
            const auto definition = value_definitions.find(value);
            if (definition == value_definitions.end()) {
                diagnose(function.id, use_block, span, "MIR instruction uses an undefined value");
                return;
            }
            const auto def_block = definition->second.first;
            const auto def_index = definition->second.second;
            if (def_block == use_block) {
                if (def_index != std::numeric_limits<std::size_t>::max() && def_index >= use_index)
                    diagnose(
                        function.id, use_block, span, "MIR value is used before its definition");
            } else {
                const auto index = block_indices.find(use_block);
                if (index == block_indices.end()
                    || !dominators[index->second].contains(def_block)) {
                    diagnose(function.id, use_block, span,
                        "MIR value definition does not dominate its use");
                }
            }
        };
        for (const auto &block : function.blocks) {
            for (std::size_t i = 0; i < block.instructions.size(); ++i) {
                const auto &instruction = block.instructions[i];
                for (const auto operand : instruction.operands)
                    check_use(operand, block.id, i, instruction.span);
                if (instruction.callee.has_value() && !function_ids.contains(*instruction.callee)) {
                    diagnose(function.id, block.id, instruction.span,
                        "MIR call refers to an unknown function");
                }
                if (instruction.opcode == MirOpcode::Call && instruction.callee.has_value()) {
                    const auto callee = std::find_if(program.functions.begin(),
                        program.functions.end(), [&](const MirFunction &candidate) {
                            return candidate.id == *instruction.callee;
                        });
                    if (callee != program.functions.end()
                        && instruction.operands.size() != callee->parameter_slots.size()) {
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

MirVerificationResult verify_mir_analysis(const MirProgram &program, bool concrete)
{
    MirVerificationResult result;
    std::unordered_set<FunctionId> function_ids;
    for (const auto &function : program.functions)
        function_ids.insert(function.id);
    const auto diagnose = [&](FunctionId function, std::string message) {
        result.diagnostics.push_back({ function, std::nullopt, { }, std::move(message) });
    };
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
        if (concrete && !function.type_parameters.empty()) {
            diagnose(function.id, "concrete MIR contains a generic function");
        }
        if (concrete) {
            for (const auto &block : function.blocks) {
                for (const auto &instruction : block.instructions) {
                    if (instruction.opcode == MirOpcode::Call
                        && !instruction.type_arguments.empty()) {
                        diagnose(function.id, "concrete MIR contains unresolved type arguments");
                    }
                }
            }
        }
    }
    return result;
}

} // namespace ryo::compiler
