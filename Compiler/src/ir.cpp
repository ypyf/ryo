#include <ryo/compiler/core.hpp>
#include <ryo/compiler/ir.hpp>
#include <ryo/compiler/primitives.hpp>

#include <algorithm>
#include <functional>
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
        mir_.file_index = function_.file_index;
        active_span_ = function_.span;
        mir_.blocks.push_back(MirBlock { .id = 0, .scope_depth = 0, .parameters = { } });
        mir_.blocks.front().span = function_.span;
        current_ = 0;
        scopes_.emplace_back();
        if (function_.receiver.has_value()) {
            const auto &receiver = *function_.receiver;
            const auto slot = make_slot(LocationRootKind::Parameter, receiver.declaration,
                receiver.type);
            mir_.slots[slot].span = receiver.span;
            if (receiver.type < program_.types.size()
                && program_.types[receiver.type].expression.kind == TypeExpr::Kind::Named
                && (program_.types[receiver.type].declaration_kind == TypeDecl::Kind::Struct
                    || program_.types[receiver.type].declaration_kind == TypeDecl::Kind::Enum)
                && !is_copy_type(receiver.type)) {
                mir_.slots[slot].storage = MirStorageKind::Heap;
            }
            slots_by_declaration_.emplace(receiver.declaration, slot);
            scopes_.back().push_back(slot);
            mir_.parameter_slots.push_back(slot);
        }
        for (const auto &parameter : function_.parameters) {
            const auto slot = make_slot(LocationRootKind::Parameter, parameter.declaration,
                parameter.type);
            mir_.slots[slot].span = parameter.span;
            if (parameter.type < program_.types.size()
                && program_.types[parameter.type].expression.kind == TypeExpr::Kind::Named
                && (program_.types[parameter.type].declaration_kind == TypeDecl::Kind::Struct
                    || program_.types[parameter.type].declaration_kind == TypeDecl::Kind::Enum)
                && !is_copy_type(parameter.type)) {
                mir_.slots[slot].storage = MirStorageKind::Heap;
            }
            slots_by_declaration_.emplace(parameter.declaration, slot);
            scopes_.back().push_back(slot);
            mir_.parameter_slots.push_back(slot);
        }
        mir_.return_type = function_.return_type;
    }

    MirFunction lower()
    {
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
            terminator.kind = has_predecessor ? MirTerminatorKind::Return
                                              : MirTerminatorKind::Unreachable;
            terminator.span = active_span_;
            mir_.blocks[current_].terminator = std::move(terminator);
        }
        return std::move(mir_);
    }

private:
    struct Value {
        ValueId id = 0;
        TypeId type = 0;
        HIRValueCategory category = HIRValueCategory::Copy;
        std::optional<SlotId> slot;
    };

    struct LoopTargets {
        BlockId condition = 0;
        BlockId exit = 0;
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
    SourceSpan active_span_;

    [[nodiscard]] const HIRDeclaration *declaration(DeclarationId id) const
    {
        const auto found = std::find_if(program_.declarations.begin(), program_.declarations.end(),
            [&](const auto &candidate) { return candidate.id == id; });
        return found == program_.declarations.end() ? nullptr : &*found;
    }

    bool is_copy_type(TypeId type_id) const
    {
        if (type_id >= program_.types.size()) {
            return true;
        }
        const auto &type = program_.types[type_id].expression;
        if (type.kind == TypeExpr::Kind::Unit || type.kind == TypeExpr::Kind::Never
            || type.kind == TypeExpr::Kind::Pointer || type.kind == TypeExpr::Kind::Borrow) {
            return true;
        }
        if (type.kind == TypeExpr::Kind::MutableBorrow) {
            return false;
        }
        if (const auto parameter = std::find(function_.type_parameters.begin(),
                function_.type_parameters.end(), type.name);
            parameter != function_.type_parameters.end()) {
            const auto index = static_cast<std::size_t>(parameter - function_.type_parameters.begin());
            return index < function_.type_parameter_constraints.size()
                && function_.type_parameter_constraints[index].has_value()
                && function_.type_parameter_constraints[index]->kind == TypeExpr::Kind::Named
                && function_.type_parameter_constraints[index]->name == "Copy";
        }
        const auto same_type = [&](const TypeExpr &left, const TypeExpr &right,
                                   const auto &self) -> bool {
            if (left.kind != right.kind || left.name != right.name
                || left.arguments.size() != right.arguments.size())
                return false;
            for (std::size_t i = 0; i < left.arguments.size(); ++i) {
                if (!self(left.arguments[i], right.arguments[i], self))
                    return false;
            }
            return true;
        };
        const auto named = std::find_if(program_.types.begin(), program_.types.end(),
            [&](const auto &candidate) {
                return candidate.expression.kind == TypeExpr::Kind::Named
                    && same_type(candidate.expression, type, same_type);
            });
        if (named == program_.types.end()) {
            return false;
        }
        if (named->declaration_kind == TypeDecl::Kind::Alias) {
            return named->underlying.has_value() && is_copy_type(*named->underlying);
        }
        if (named->declaration_kind == TypeDecl::Kind::NewType) {
            return named->has_copy_marker
                && (!named->underlying.has_value() || is_copy_type(*named->underlying));
        }
        if (!named->has_copy_marker)
            return false;
        if (named->declaration_kind == TypeDecl::Kind::Struct) {
            return std::all_of(named->fields.begin(), named->fields.end(),
                [&](const HIRField &field) { return is_copy_type(field.type); });
        }
        if (named->declaration_kind == TypeDecl::Kind::Enum) {
            return std::all_of(named->variants.begin(), named->variants.end(),
                [&](const HIRVariant &variant) {
                    return !variant.payload.has_value() || is_copy_type(*variant.payload);
                });
        }
        return false;
    }

    SlotId make_slot(LocationRootKind root_kind, DeclarationId root, TypeId type,
        std::vector<LocationProjection> projections = { })
    {
        const auto id = static_cast<SlotId>(mir_.slots.size());
        mir_.slots.push_back({ .id = id, .root_kind = root_kind, .root_declaration = root, .type = type, .projections = std::move(projections), .scope_depth = static_cast<std::uint32_t>(scopes_.empty() ? 0 : scopes_.size() - 1), .raw_pointer_value = std::nullopt, .span = active_span_, .storage = MirStorageKind::Unknown });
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
        std::optional<ValueId> raw_pointer_value = std::nullopt)
    {
        const auto &base_slot = mir_.slots[base];
        auto projections = base_slot.projections;
        projections.push_back({ kind, member });
        const auto slot = make_slot(base_slot.root_kind, base_slot.root_declaration, type,
            std::move(projections));
        mir_.slots[slot].raw_pointer_value = raw_pointer_value.has_value()
            ? raw_pointer_value
            : base_slot.raw_pointer_value;
        mir_.slots[slot].storage = base_slot.storage;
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
                    current = project_slot(pointer->slot.value_or(temporary_slot(pointer->type)),
                        0, path.result_type, LocationProjection::Kind::Dereference, pointer->id);
                }
            } else {
                if (path.root.declaration.has_value()) {
                    const auto found = slots_by_declaration_.find(*path.root.declaration);
                    if (found != slots_by_declaration_.end())
                        current = found->second;
                }
            }
            if (current.has_value()) {
                for (const auto &projection : path.projections) {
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
            type < program_.types.size() ? category_for_type(type) : HIRValueCategory::Copy,
            destination };
        mir_.blocks[current_].instructions.push_back(std::move(instruction));
        return result;
    }

    HIRValueCategory category_for_type(TypeId type) const
    {
        if (type >= program_.types.size()) {
            return HIRValueCategory::Copy;
        }
        const auto kind = program_.types[type].expression.kind;
        if (kind == TypeExpr::Kind::Never)
            return HIRValueCategory::Never;
        if (kind == TypeExpr::Kind::Borrow)
            return HIRValueCategory::SharedBorrow;
        if (kind == TypeExpr::Kind::MutableBorrow)
            return HIRValueCategory::MutableBorrow;
        return is_copy_type(type) ? HIRValueCategory::Copy : HIRValueCategory::Owned;
    }

    std::optional<Value> load_slot(SlotId slot, bool consume)
    {
        const auto &typed_slot = mir_.slots[slot];
        const auto slot_type = typed_slot.type;
        const bool copy = is_copy_type(slot_type);
        const bool raw_dereference = std::any_of(typed_slot.projections.begin(),
            typed_slot.projections.end(), [](const LocationProjection &projection) {
                return projection.kind == LocationProjection::Kind::Dereference;
            });
        const auto opcode = raw_dereference ? MirOpcode::RawRead
            : copy                          ? MirOpcode::Copy
                                            : (consume ? MirOpcode::Move : MirOpcode::Read);
        const auto destination = !copy && consume ? std::optional<SlotId> {
            temporary_slot(slot_type)
        }
                                                  : std::nullopt;
        std::vector<ValueId> operands;
        if (raw_dereference && typed_slot.raw_pointer_value.has_value()) {
            operands.push_back(*typed_slot.raw_pointer_value);
        }
        auto value = emit(opcode, slot_type, { }, std::move(operands), { slot }, destination);
        if (value.has_value() && copy)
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
        if ((expression.kind == HIRExpressionKind::Read || expression.kind == HIRExpressionKind::Read
                || expression.kind == HIRExpressionKind::Dereference)
            && expression.category == HIRValueCategory::Location) {
            const auto slot = lower_slot(expression_id);
            return slot.has_value() ? load_slot(*slot, consume) : std::nullopt;
        }
        if ((expression.kind == HIRExpressionKind::BorrowShared
                || expression.kind == HIRExpressionKind::BorrowMutable)
            && expression.operand.has_value()) {
            const auto slot = lower_slot(*expression.operand);
            if (!slot.has_value())
                return std::nullopt;
            const auto source_type = mir_.slots[*slot].type;
            const auto source_kind = source_type < program_.types.size()
                ? program_.types[source_type].expression.kind
                : TypeExpr::Kind::Named;
            const bool reborrow = source_kind == TypeExpr::Kind::MutableBorrow;
            return emit(expression.kind == HIRExpressionKind::BorrowMutable
                    ? (reborrow ? MirOpcode::ReborrowMutable : MirOpcode::BorrowMutable)
                    : (reborrow ? MirOpcode::ReborrowShared : MirOpcode::BorrowShared),
                expression.type, { }, { }, { *slot });
        }
        if (expression.kind == HIRExpressionKind::Drop && expression.operand.has_value()) {
            const auto argument = lower_slot(*expression.operand);
            if (argument.has_value())
                emit(MirOpcode::Drop, expression.type, { }, { }, { *argument },
                    std::nullopt, false);
            return emit(MirOpcode::Constant, expression.type, "()");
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
            auto result = emit(MirOpcode::Print, expression.type, { }, std::move(operands),
                std::move(slots));
            mir_.blocks[current_].instructions.back().print_type = source.type;
            return result;
        }
        if (expression.kind == HIRExpressionKind::AddressOf && expression.operand.has_value()) {
            const auto slot = lower_slot(*expression.operand);
            if (!slot.has_value())
                return std::nullopt;
            return emit(MirOpcode::AddressOf, expression.type, { }, { }, { *slot });
        }
        if (expression.kind == HIRExpressionKind::Binary
            && expression.left.has_value() && expression.right.has_value()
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
            branch.successors = { edge(conjunction ? right_block : short_block,
                                      MirEdgeKind::True),
                edge(conjunction ? short_block : right_block,
                    MirEdgeKind::False) };
            mir_.blocks[current_].terminator = std::move(branch);
            current_ = right_block;
            const auto right = lower_expression(*expression.right, false);
            if (right.has_value())
                branch_to(merge_block, MirEdgeKind::Normal, { right->id });
            current_ = short_block;
            const auto short_value = emit(MirOpcode::Constant, expression.type,
                conjunction ? "false" : "true");
            if (short_value.has_value()) {
                branch_to(merge_block, MirEdgeKind::Normal, { short_value->id });
            }
            current_ = merge_block;
            return Value { merged_value, expression.type, HIRValueCategory::Copy, std::nullopt };
        }
        std::vector<ValueId> operands;
        std::vector<DeclarationId> members;
        if (expression.kind == HIRExpressionKind::Call && expression.receiver.has_value()
            && expression.resolved_call.has_value()) {
            const auto function = std::find_if(program_.functions.begin(), program_.functions.end(),
                [&](const HIRFunction &item) { return item.id == expression.resolved_call->function; });
            if (function == program_.functions.end() || !function->receiver.has_value())
                return std::nullopt;
            const auto &receiver_parameter = *function->receiver;
            const auto &receiver_type = program_.types[receiver_parameter.type].expression;
            std::optional<Value> receiver;
            if (receiver_type.kind == TypeExpr::Kind::Borrow
                || receiver_type.kind == TypeExpr::Kind::MutableBorrow) {
                const auto source = lower_slot(*expression.receiver);
                if (!source.has_value())
                    return std::nullopt;
                const auto source_type = mir_.slots[*source].type;
                const auto source_kind = source_type < program_.types.size()
                    ? program_.types[source_type].expression.kind
                    : TypeExpr::Kind::Named;
                const bool reborrow = source_kind == TypeExpr::Kind::MutableBorrow;
                receiver = emit(receiver_type.kind == TypeExpr::Kind::MutableBorrow
                        ? (reborrow ? MirOpcode::ReborrowMutable : MirOpcode::BorrowMutable)
                        : (reborrow ? MirOpcode::ReborrowShared : MirOpcode::BorrowShared),
                    receiver_parameter.type, { }, { }, { *source });
            } else {
                receiver = lower_expression(*expression.receiver, true);
            }
            if (!receiver.has_value())
                return std::nullopt;
            operands.push_back(receiver->id);
        }
        for (const auto &argument_info : expression.arguments) {
            const auto &argument_expression = program_.expressions[argument_info.value];
            std::optional<Value> argument;
            const auto parameter_kind = argument_info.parameter_type < program_.types.size()
                ? program_.types[argument_info.parameter_type].expression.kind
                : TypeExpr::Kind::Named;
            const bool implicit_borrow = argument_expression.type != argument_info.parameter_type
                && argument_expression.category == HIRValueCategory::Location
                && (parameter_kind == TypeExpr::Kind::Borrow
                    || parameter_kind == TypeExpr::Kind::MutableBorrow);
            const auto actual_kind = argument_expression.type < program_.types.size()
                ? program_.types[argument_expression.type].expression.kind
                : TypeExpr::Kind::Named;
            const bool mutable_reborrow = argument_expression.category == HIRValueCategory::Location
                && actual_kind == TypeExpr::Kind::MutableBorrow
                && (parameter_kind == TypeExpr::Kind::Borrow
                    || parameter_kind == TypeExpr::Kind::MutableBorrow);
            if (implicit_borrow || mutable_reborrow) {
                const auto source = lower_slot(argument_info.value);
                if (!source.has_value())
                    return std::nullopt;
                argument = emit(parameter_kind == TypeExpr::Kind::MutableBorrow
                        ? (mutable_reborrow ? MirOpcode::ReborrowMutable : MirOpcode::BorrowMutable)
                        : (mutable_reborrow ? MirOpcode::ReborrowShared : MirOpcode::BorrowShared),
                    argument_info.parameter_type, { }, { }, { *source });
            } else {
                argument = lower_expression(argument_info.value, true);
            }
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
        } else if ((expression.kind == HIRExpressionKind::Allocate
                       || expression.kind == HIRExpressionKind::Convert
                       || expression.kind == HIRExpressionKind::Unary)
            && expression.operand.has_value()) {
            const auto value = lower_expression(*expression.operand, true);
            if (!value.has_value())
                return std::nullopt;
            operands.push_back(value->id);
        } else if (expression.kind == HIRExpressionKind::Binary
            && expression.left.has_value() && expression.right.has_value()) {
            const auto left = lower_expression(*expression.left, false);
            const auto right = lower_expression(*expression.right, false);
            if (!left.has_value() || !right.has_value())
                return std::nullopt;
            operands.push_back(left->id);
            operands.push_back(right->id);
        }

        MirOpcode opcode = MirOpcode::Copy;
        std::string text = expression.operation;
        switch (expression.kind) {
        case HIRExpressionKind::Integer:
        case HIRExpressionKind::String:
        case HIRExpressionKind::Boolean:
        case HIRExpressionKind::Unit:
            opcode = MirOpcode::Constant;
            break;
        case HIRExpressionKind::ConstructStruct:
            opcode = MirOpcode::ConstructStruct;
            for (const auto &field : expression.field_values)
                members.push_back(field.first);
            break;
        case HIRExpressionKind::Allocate:
            opcode = MirOpcode::Allocate;
            break;
        case HIRExpressionKind::ConstructEnum:
            opcode = MirOpcode::ConstructEnum;
            break;
        case HIRExpressionKind::Convert:
            opcode = MirOpcode::Convert;
            break;
        case HIRExpressionKind::Call:
            opcode = MirOpcode::Call;
            break;
        case HIRExpressionKind::Dereference:
            opcode = MirOpcode::RawRead;
            break;
        case HIRExpressionKind::Unary:
            opcode = MirOpcode::Unary;
            break;
        case HIRExpressionKind::Binary:
            opcode = MirOpcode::Binary;
            break;
        case HIRExpressionKind::Read:
            opcode = MirOpcode::Copy;
            break;
        case HIRExpressionKind::BorrowShared:
        case HIRExpressionKind::BorrowMutable:
        case HIRExpressionKind::AddressOf:
        case HIRExpressionKind::Panic:
        case HIRExpressionKind::Drop:
        case HIRExpressionKind::Print:
            return std::nullopt;
        }
        const auto destination = expression.category == HIRValueCategory::Owned
                && !is_copy_type(expression.type)
            ? std::optional<SlotId> { temporary_slot(expression.type) }
            : std::nullopt;
        auto result = emit(opcode, expression.type, std::move(text), std::move(operands), { },
            destination);
        if (result.has_value()) {
            if (destination.has_value()) {
                mir_.slots[*destination].storage = expression.kind == HIRExpressionKind::Allocate
                    ? MirStorageKind::Heap
                    : expression.kind == HIRExpressionKind::ConstructStruct
                    ? MirStorageKind::Stack
                    : expression.kind == HIRExpressionKind::Call
                    ? MirStorageKind::Heap
                    : mir_.slots[*destination].storage;
                if (expression.kind == HIRExpressionKind::Call
                    && is_copy_type(expression.type)) {
                    mir_.slots[*destination].storage = MirStorageKind::Stack;
                }
            }
            if (expression.resolved_call.has_value()) {
                mir_.blocks[current_].instructions.back().callee = expression.resolved_call->function;
                mir_.blocks[current_].instructions.back().type_arguments = expression.resolved_call->type_arguments;
            }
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
            const auto slot = make_slot(LocationRootKind::Local, binding.declaration,
                binding.type);
            slots_by_declaration_.emplace(binding.declaration, slot);
            scopes_.back().push_back(slot);
            const auto initial = statement.expression.has_value()
                ? lower_expression(*statement.expression, true)
                : std::nullopt;
            if (initial.has_value())
                emit(MirOpcode::Initialize, binding.type, { },
                    { initial->id }, { initial->slot.value_or(slot) }, slot, false);
            if (initial.has_value() && initial->slot.has_value()) {
                mir_.slots[slot].storage = mir_.slots[*initial->slot].storage;
            }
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
            const bool raw_dereference = std::any_of(
                mir_.slots[*destination].projections.begin(),
                mir_.slots[*destination].projections.end(),
                [](const LocationProjection &projection) {
                    return projection.kind == LocationProjection::Kind::Dereference;
                });
            std::vector<ValueId> operands;
            if (raw_dereference && mir_.slots[*destination].raw_pointer_value.has_value()) {
                operands.push_back(*mir_.slots[*destination].raw_pointer_value);
            }
            operands.push_back(value->id);
            emit(raw_dereference ? MirOpcode::RawWrite : MirOpcode::Assign,
                mir_.slots[*destination].type, { }, std::move(operands),
                { *destination, value->slot.value_or(*destination) }, *destination, false);
            if (value->slot.has_value()) {
                mir_.slots[*destination].storage = mir_.slots[*value->slot].storage;
            }
            return;
        }
        if (statement.kind == HIRStatementKind::Expression && statement.expression.has_value()) {
            const auto value = lower_expression(*statement.expression, false);
            if (value.has_value() && value->category == HIRValueCategory::Owned
                && value->slot.has_value()) {
                emit(MirOpcode::Drop, value->type, { }, { }, { *value->slot },
                    std::nullopt, false);
            }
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
            branch.successors = { edge(then_block, MirEdgeKind::True),
                edge(else_block, MirEdgeKind::False) };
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
            branch.successors = { edge(body, MirEdgeKind::True),
                edge(exit, MirEdgeKind::False) };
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
            const auto source_slot = scrutinee_slot.has_value()
                ? scrutinee_slot
                : value->slot;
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
                    statement.cases[i].variant, std::nullopt, { }, statement.span, { } });
            }
            mir_.blocks[current_].terminator = std::move(terminator);
            for (std::size_t i = 0; i < statement.cases.size(); ++i) {
                current_ = targets[i];
                scopes_.emplace_back();
                mir_.blocks[current_].scope_depth = static_cast<std::uint32_t>(scopes_.size() - 1);
                const auto &clause = statement.cases[i];
                if (clause.binding.has_value()) {
                    const auto binding = *clause.binding;
                    const auto slot = make_slot(LocationRootKind::Local, binding.declaration,
                        binding.type);
                    slots_by_declaration_.emplace(binding.declaration, slot);
                    scopes_.back().push_back(slot);
                    if (source_slot.has_value()) {
                        const auto opcode = is_copy_type(binding.type)
                            ? MirOpcode::Copy
                            : MirOpcode::Move;
                        emit(opcode, binding.type, { }, { value->id },
                            { *source_slot }, slot, false);
                        mir_.blocks[current_].instructions.back().variant = clause.variant;
                    }
                } else if (clause.discard_payload && source_slot.has_value()
                    && !is_copy_type(value->type)) {
                    emit(MirOpcode::Drop, value->type, { }, { }, { *source_slot },
                        std::nullopt, false);
                }
                lower_statements(clause.body, false);
                scopes_.pop_back();
                branch_to(merge);
            }
            current_ = merge;
            return;
        }
        if ((statement.kind == HIRStatementKind::Break || statement.kind == HIRStatementKind::Continue)
            && !loops_.empty()) {
            branch_to(statement.kind == HIRStatementKind::Break ? loops_.back().exit
                                                                : loops_.back().condition,
                statement.kind == HIRStatementKind::Break ? MirEdgeKind::Break
                                                          : MirEdgeKind::Continue);
        }
    }

    MirEdge edge(BlockId target, MirEdgeKind kind)
    {
        return { next_edge_++, target, kind, std::nullopt, std::nullopt, { }, active_span_, { } };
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
        const std::unordered_map<const Expr *, HIRValueCategory> &expression_categories,
        const std::unordered_map<const Expr *, std::vector<TypeExpr>> &expression_type_arguments,
        const std::unordered_map<const TypeExpr *, const TypeDecl *> &resolved_type_references)
        : files_(files)
        , expression_types_(expression_types)
        , expression_categories_(expression_categories)
        , expression_type_arguments_(expression_type_arguments)
        , resolved_type_references_(resolved_type_references)
    {
    }

    HIRProgram build()
    {
        register_core_types();
        predeclare();
        for (std::size_t file = 0; file < files_.size(); ++file) {
            for (std::size_t index = 0; index < files_[file].declarations.size(); ++index) {
                if (const auto *function = std::get_if<FuncDecl>(
                        &files_[file].declarations[index].value)) {
                    if (function->name == "Copy" && function->receiver.has_value())
                        continue;
                    build_function(*function, function_ids_.at(function), file);
                }
            }
        }
        instantiate_generic_enums();
        for (const auto &function : program_.functions) {
            if (function.name != "Drop" || !function.receiver.has_value())
                continue;
            const auto &receiver = program_.types[function.receiver->type].expression;
            const auto &type = receiver.arguments.empty() ? receiver : receiver.arguments.front();
            auto owner_type = type;
            if (owner_type.kind == TypeExpr::Kind::Borrow
                || owner_type.kind == TypeExpr::Kind::MutableBorrow
                || owner_type.kind == TypeExpr::Kind::Pointer) {
                owner_type.kind = TypeExpr::Kind::Named;
            }
            const auto type_id = intern_type(owner_type);
            if (type_id < program_.types.size())
                program_.types[type_id].drop_function = function.id;
        }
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
            if (const auto found = source_declarations_by_name_.find(type.name);
                found != source_declarations_by_name_.end()) {
                type.declaration = found->second;
            } else if (const auto core = core_declarations_by_name_.find(type.name);
                core != core_declarations_by_name_.end()) {
                type.declaration = core->second;
            }
        }
        for (std::size_t index = 0; index < source.arguments.size(); ++index) {
            type.arguments[index] = resolve_type_identity(source.arguments[index]);
        }
        return type;
    }

    [[nodiscard]] TypeId intern_type(const TypeExpr &source)
    {
        return ryo::compiler::intern_type(program_, resolve_type_identity(source));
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
            const auto *primitive = source_declaration.is_primitive
                ? core_primitive(source_declaration)
                : nullptr;
            program_.types[type].has_copy_marker = primitive != nullptr && primitive->copy;
            program_.types[type].parameters.clear();
            program_.types[type].parameters = source_declaration.parameters;
            if (primitive != nullptr) {
                program_.types[type].layout = primitive->layout;
            }
            const auto declaration_id = add_declaration(HIRDeclarationKind::Type,
                source_declaration.name, type, std::nullopt, { });
            program_.types[type].declaration = declaration_id;
            types_by_name_.insert_or_assign(source_declaration.name, declaration_id);
        }
    }

    const std::vector<SourceFile> &files_;
    const std::unordered_map<const Expr *, TypeExpr> &expression_types_;
    const std::unordered_map<const Expr *, HIRValueCategory> &expression_categories_;
    const std::unordered_map<const Expr *, std::vector<TypeExpr>> &expression_type_arguments_;
    const std::unordered_map<const TypeExpr *, const TypeDecl *> &resolved_type_references_;
    std::unordered_map<std::string, const TypeDecl *> core_declarations_by_name_;
    std::unordered_map<std::string, const TypeDecl *> source_declarations_by_name_;
    HIRProgram program_;
    DeclarationId next_declaration_ = 0;
    FunctionId next_function_ = 0;
    std::unordered_map<const FuncDecl *, DeclarationId> function_declarations_;
    std::unordered_map<const FuncDecl *, FunctionId> function_ids_;
    std::unordered_map<FunctionId, const FuncDecl *> function_sources_;
    std::unordered_map<const TypeDecl *, DeclarationId> type_declarations_;
    std::unordered_map<std::string, DeclarationId> functions_by_name_;
    std::unordered_map<std::string, DeclarationId> types_by_name_;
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

    bool is_copy_type(TypeId type_id) const
    {
        if (type_id >= program_.types.size())
            return false;
        const auto &type = program_.types[type_id];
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
        if (type.has_copy_marker && type.declaration_kind == TypeDecl::Kind::NewType
            && !type.underlying.has_value())
            return true;
        if (type.declaration_kind == TypeDecl::Kind::Alias) {
            return type.underlying.has_value() && is_copy_type(*type.underlying);
        }
        if (type.declaration_kind == TypeDecl::Kind::NewType) {
            return type.has_copy_marker
                && (!type.underlying.has_value() || is_copy_type(*type.underlying));
        }
        if (!type.has_copy_marker)
            return false;
        if (type.declaration_kind == TypeDecl::Kind::Struct) {
            return std::all_of(type.fields.begin(), type.fields.end(),
                [&](const HIRField &field) { return is_copy_type(field.type); });
        }
        if (type.declaration_kind == TypeDecl::Kind::Enum) {
            return std::all_of(type.variants.begin(), type.variants.end(),
                [&](const HIRVariant &variant) {
                    return !variant.payload.has_value() || is_copy_type(*variant.payload);
                });
        }
        return false;
    }

    std::optional<HIRLocationPath> location_for(NodeId id)
    {
        if (id >= program_.expressions.size())
            return std::nullopt;
        auto &expression = program_.expressions[id];
        if (expression.location.has_value())
            return expression.location;
        if (expression.kind == HIRExpressionKind::Read
            && expression.declaration.has_value() && expression.operand.has_value()) {
            auto base = location_for(*expression.operand);
            const auto *field = find_declaration(*expression.declaration);
            if (!base.has_value() || field == nullptr)
                return std::nullopt;
            base->projections.push_back({ HIRLocationProjection::Kind::Field, field->id });
            base->result_type = field->type;
            expression.location = *base;
            return expression.location;
        }
        if (expression.kind == HIRExpressionKind::Read
            && expression.declaration.has_value()) {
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
                { },
                declaration->type, declaration->type };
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
            if (expression.kind == HIRExpressionKind::Allocate
                || expression.kind == HIRExpressionKind::Drop
                || expression.kind == HIRExpressionKind::AddressOf
                || expression.kind == HIRExpressionKind::BorrowShared
                || expression.kind == HIRExpressionKind::BorrowMutable
                || expression.kind == HIRExpressionKind::Unary
                || expression.kind == HIRExpressionKind::Convert) {
            }
        }
    }

    DeclarationId add_declaration(HIRDeclarationKind kind, std::string name, TypeId type,
        std::optional<DeclarationId> parent = std::nullopt, SourceSpan span = { })
    {
        const auto id = next_declaration_++;
        span.file_index = current_file_;
        program_.declarations.push_back({ id, kind, std::move(name), current_file_, parent,
            type, span });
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

    void instantiate_generic_enums()
    {
        for (std::size_t index = 0; index < program_.types.size(); ++index) {
            const auto expression = program_.types[index].expression;
            if (expression.kind != TypeExpr::Kind::Named || expression.arguments.empty()
                || !program_.types[index].parameters.empty())
                continue;
            const auto declaration = std::find_if(program_.types.begin(), program_.types.end(),
                [&](const HIRType &candidate) {
                    return candidate.id != index
                        && candidate.expression.kind == TypeExpr::Kind::Named
                        && ((candidate.expression.declaration != nullptr
                                && candidate.expression.declaration == expression.declaration)
                            || (candidate.expression.declaration == nullptr
                                && expression.declaration == nullptr
                                && candidate.expression.name == expression.name))
                        && candidate.expression.arguments.empty()
                        && candidate.declaration_kind == TypeDecl::Kind::Enum;
                });
            if (declaration == program_.types.end())
                continue;
            const auto parameters = declaration->parameters;
            const auto variants = declaration->variants;
            const auto fields = declaration->fields;
            const auto kind = declaration->declaration_kind;
            if (parameters.size() != expression.arguments.size())
                continue;
            program_.types[index].parameters = parameters;
            program_.types[index].parameter_constraints = declaration->parameter_constraints;
            program_.types[index].has_copy_marker = declaration->has_copy_marker;
            program_.types[index].declaration_kind = kind;
            for (const auto &field : fields) {
                const auto &field_type = program_.types[field.type].expression;
                const auto instantiated = substitute_type(field_type, parameters,
                    expression.arguments);
                program_.types[index].fields.push_back({ field.declaration, field.name,
                    intern_type(instantiated), field.is_private, field.span });
            }
            for (const auto &variant : variants) {
                auto payload = variant.payload;
                if (payload.has_value()) {
                    const auto payload_expression = program_.types[*payload].expression;
                    payload = intern_type(substitute_type(payload_expression,
                        parameters, expression.arguments));
                }
                program_.types[index].variants.push_back({ variant.declaration, variant.name,
                    payload, variant.is_private, variant.span });
            }
        }
    }

    void predeclare()
    {
        for (const auto &file : files_) {
            for (const auto &top : file.declarations) {
                if (const auto *type = std::get_if<TypeDecl>(&top.value)) {
                    source_declarations_by_name_.insert_or_assign(type->name, type);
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
                    const auto declaration = add_declaration(HIRDeclarationKind::Type,
                        type->name, type_id, std::nullopt, type->span);
                    type_declarations_.emplace(type, declaration);
                    program_.types[type_id].declaration = declaration;
                    types_by_name_.insert_or_assign(type->name, declaration);
                    program_.types[type_id].fields.clear();
                    program_.types[type_id].variants.clear();
                    program_.types[type_id].interface_methods.clear();
                    program_.types[type_id].embedded_interfaces.clear();
                    program_.types[type_id].underlying.reset();
                    program_.types[type_id].has_copy_marker = false;
                    program_.types[type_id].layout.reset();
                    program_.types[type_id].drop_function.reset();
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
                        const auto field_id = add_declaration(HIRDeclarationKind::Field,
                            field.name, field_type, declaration, field_span);
                        program_.types[type_id].fields.push_back({ field_id, field.name, field_type,
                            field.is_private, field_span });
                    }
                    for (const auto &variant : type->variants) {
                        auto variant_span = variant.span;
                        variant_span.file_index = current_file_;
                        const auto payload = variant.payload.has_value()
                            ? std::optional<TypeId> { intern_type(*variant.payload) }
                            : std::nullopt;
                        const auto variant_id = add_declaration(HIRDeclarationKind::Variant,
                            variant.name, payload.value_or(type_id), declaration, variant_span);
                        program_.types[type_id].variants.push_back({ variant_id, variant.name, payload,
                            variant.is_private, variant_span });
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
                        program_.types[type_id].interface_methods.push_back(std::move(lowered_method));
                    }
                    for (const auto &embedded : type->embedded_interfaces) {
                        program_.types[type_id].embedded_interfaces.push_back(intern_type(embedded));
                    }
                } else {
                    const auto &function = std::get<FuncDecl>(top.value);
                    const auto function_id = next_function_++;
                    const auto return_type = intern_type(
                        function.return_type.value_or(TypeExpr { TypeExpr::Kind::Unit, { }, { }, { } }));
                    const auto declaration = add_declaration(HIRDeclarationKind::Function,
                        function.name, return_type, std::nullopt, function.span);
                    function_declarations_.emplace(&function, declaration);
                    function_ids_.emplace(&function, function_id);
                    function_sources_.emplace(function_id, &function);
                    if (function.receiver.has_value()) {
                        methods_by_name_.emplace(
                            function.receiver->type.name + "." + function.name, declaration);
                    } else {
                        functions_by_name_.emplace(function.name, declaration);
                    }
                }
            }
        }

        // Copy is a declaration marker.  Keep the fact on the HIR type so later
        // stages do not have to recover it from source declarations.
        for (const auto &file : files_) {
            for (const auto &top : file.declarations) {
                const auto *function = std::get_if<FuncDecl>(&top.value);
                if (function == nullptr || function->name != "Copy"
                    || !function->receiver.has_value()) {
                    continue;
                }
                const auto receiver_type = intern_type(function->receiver->type);
                const auto &receiver_expression = program_.types[receiver_type].expression;
                const auto found = std::find_if(program_.types.begin(), program_.types.end(),
                    [&](const HIRType &type) {
                        return type.expression.kind == TypeExpr::Kind::Named
                            && type.expression.declaration != nullptr
                            && type.expression.declaration == receiver_expression.declaration;
                    });
                if (found != program_.types.end()) {
                    found->has_copy_marker = true;
                }
            }
        }
    }

    HIRParameter add_parameter(const Parameter &parameter, HIRDeclarationKind kind)
    {
        const auto type = intern_type(parameter.type);
        const auto declaration = add_declaration(kind, parameter.name, type,
            current_function_declaration_, parameter.span);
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
        typed.span = function.span;
        typed.span.file_index = file;
        typed.return_type = intern_type(function.return_type.value_or(
            TypeExpr { TypeExpr::Kind::Unit, { }, { }, { } }));
        if (function.receiver.has_value()) {
            typed.receiver = add_parameter(*function.receiver, HIRDeclarationKind::Parameter);
        }
        for (const auto &parameter : function.parameters) {
            typed.parameters.push_back(add_parameter(parameter, HIRDeclarationKind::Parameter));
        }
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
                const auto expected = source->kind == Stmt::Kind::Local
                        && source->declared_type.has_value()
                    ? std::optional<TypeId> { intern_type(*source->declared_type) }
                    : std::nullopt;
                typed.expression = build_expression(*source->expression, expected);
            }
            if (source->second_expression != nullptr) {
                const auto expected = source->kind == Stmt::Kind::Assignment
                        && typed.expression.has_value()
                    ? std::optional<TypeId> { program_.expressions[*typed.expression].type }
                    : std::nullopt;
                typed.second_expression = build_expression(*source->second_expression, expected);
            }
            if (source->kind == Stmt::Kind::Local && typed.expression.has_value()) {
                const auto type = source->declared_type.has_value()
                    ? intern_type(*source->declared_type)
                    : program_.expressions[*typed.expression].type;
                const auto declaration = add_declaration(HIRDeclarationKind::Local,
                    source->name, type, current_function_declaration_, source->span);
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
                    clause.variant = resolve_variant(switch_type, pattern.variant);
                    clause.discard_payload = pattern.discard;
                    scopes_.emplace_back();
                    if (pattern.binding.has_value()) {
                        const auto payload_type = variant_payload_type(switch_type,
                            pattern.variant)
                                                      .value_or(0);
                        const auto declaration = add_declaration(HIRDeclarationKind::Local,
                            *pattern.binding, payload_type, current_function_declaration_,
                            pattern.span);
                        scopes_.back().emplace(*pattern.binding, declaration);
                        clause.binding = HIRParameter { declaration, *pattern.binding,
                            payload_type, { current_file_, pattern.span.begin_offset, pattern.span.end_offset } };
                    }
                    clause.body = build_statements(*bodies[case_index], false);
                    scopes_.pop_back();
                    typed.cases.push_back(std::move(clause));
                }
                if (source->pattern.has_value() && typed.expression.has_value()) {
                    const auto type = std::find_if(program_.types.begin(), program_.types.end(),
                        [&](const HIRType &candidate) {
                            return candidate.expression.kind == TypeExpr::Kind::Named
                                && candidate.expression.name == switch_type.name;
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

    NodeId build_expression(const Expr &source,
        std::optional<TypeId> expected_type = std::nullopt)
    {
        HIRExpression typed;
        typed.id = static_cast<NodeId>(program_.expressions.size());
        typed.span = source.span;
        typed.span.file_index = current_file_;
        typed.kind = source.kind == Expr::Kind::Integer                  ? HIRExpressionKind::Integer
            : source.kind == Expr::Kind::String                          ? HIRExpressionKind::String
            : source.kind == Expr::Kind::Boolean                         ? HIRExpressionKind::Boolean
            : source.kind == Expr::Kind::Unit                            ? HIRExpressionKind::Unit
            : source.kind == Expr::Kind::Name                            ? HIRExpressionKind::Read
            : source.kind == Expr::Kind::Selector                        ? HIRExpressionKind::Read
            : source.kind == Expr::Kind::StructLiteral                   ? HIRExpressionKind::ConstructStruct
            : source.kind == Expr::Kind::Unary && source.value == "&"  ? HIRExpressionKind::BorrowShared
            : source.kind == Expr::Kind::Unary && source.value == "&mut" ? HIRExpressionKind::BorrowMutable
            : source.kind == Expr::Kind::Unary && source.value == "*"    ? HIRExpressionKind::Dereference
            : source.kind == Expr::Kind::Unary                           ? HIRExpressionKind::Unary
            : source.kind == Expr::Kind::Binary                          ? HIRExpressionKind::Binary
                                                                         : HIRExpressionKind::Call;
        typed.literal = source.value;
        typed.operation = source.value;
        if (const auto found = expression_types_.find(&source); found != expression_types_.end()) {
            typed.type = intern_type(found->second);
        } else if (expected_type.has_value()) {
            typed.type = *expected_type;
        }
        if (const auto found = expression_categories_.find(&source);
            found != expression_categories_.end()) {
            typed.category = found->second;
        }
        std::vector<NodeId> children;
        std::optional<DeclarationId> variant_declaration;
        if (source.kind == Expr::Kind::Selector && !source.children.empty()
            && source.children.front()->kind == Expr::Kind::Name) {
            const auto qualifier = resolve_name(source.children.front()->value);
            const auto *declaration = qualifier.has_value()
                ? find_declaration(*qualifier)
                : nullptr;
            if (declaration != nullptr && declaration->kind == HIRDeclarationKind::Type) {
                const auto selected = resolve_selector(declaration->type, source.value);
                const auto *member = selected.has_value() ? find_declaration(*selected) : nullptr;
                if (member != nullptr && member->kind == HIRDeclarationKind::Variant) {
                    variant_declaration = member->id;
                }
            }
        }
        for (std::size_t index = 0; index < source.children.size(); ++index) {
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
            typed.declaration = resolve_name(source.value);
        } else if (source.kind == Expr::Kind::Selector) {
            if (variant_declaration.has_value()) {
                typed.declaration = variant_declaration;
                typed.kind = HIRExpressionKind::ConstructEnum;
                typed.variant = typed.declaration;
            } else if (!children.empty()) {
                typed.operand = children.front();
                typed.declaration = resolve_selector(
                    program_.expressions[children.front()].type, source.value);
            }
        } else if (source.kind == Expr::Kind::Unary && !children.empty()) {
            typed.operand = children.front();
        } else if (source.kind == Expr::Kind::Binary && children.size() == 2) {
            typed.left = children[0];
            typed.right = children[1];
        }
        if (source.kind == Expr::Kind::Call && !source.children.empty()) {
            const auto &callee = *source.children.front();
            const auto callee_id = children.front();
            const auto target_decl = program_.expressions[callee_id].declaration;
            const auto target = target_decl.has_value()
                ? find_declaration(*target_decl)
                : nullptr;
            if (callee.kind == Expr::Kind::Name && !target_decl.has_value()
                && (callee.value == "new" || callee.value == "drop"
                    || callee.value == "panic" || callee.value == "print"
                    || callee.value == "addr")) {
                const auto intrinsic = callee.value == "new" ? HIRIntrinsic::New
                    : callee.value == "drop"                 ? HIRIntrinsic::Drop
                    : callee.value == "addr"                 ? HIRIntrinsic::Addr
                    : callee.value == "print"                ? HIRIntrinsic::Print
                                                             : HIRIntrinsic::Panic;
                typed.intrinsic = intrinsic;
                typed.kind = intrinsic == HIRIntrinsic::New ? HIRExpressionKind::Allocate
                    : intrinsic == HIRIntrinsic::Drop       ? HIRExpressionKind::Drop
                    : intrinsic == HIRIntrinsic::Addr       ? HIRExpressionKind::AddressOf
                    : intrinsic == HIRIntrinsic::Print      ? HIRExpressionKind::Print
                                                            : HIRExpressionKind::Panic;
                if (children.size() > 1) {
                    typed.operand = children[1];
                    if (intrinsic == HIRIntrinsic::Print) {
                        const auto operand_type = program_.expressions[children[1]].type;
                        typed.arguments.push_back({ children[1], operand_type,
                            HIRTransferMode::SharedBorrow });
                    }
                }
            } else if (target != nullptr && target->kind == HIRDeclarationKind::Variant) {
                typed.kind = HIRExpressionKind::ConstructEnum;
                typed.variant = target->id;
                if (children.size() > 1)
                    typed.operand = children[1];
            } else {
                if (callee.kind == Expr::Kind::Selector && !children.empty()) {
                    const auto &selector = program_.expressions[children.front()];
                    typed.receiver = selector.operand;
                }
                if (target != nullptr
                    && target->kind == HIRDeclarationKind::Type) {
                    typed.kind = HIRExpressionKind::Convert;
                    if (children.size() > 1)
                        typed.operand = children[1];
                }
                if (target_decl.has_value()) {
                    const auto found = std::find_if(function_ids_.begin(), function_ids_.end(),
                        [&](const auto &item) {
                            return function_declarations_.at(item.first) == *target_decl;
                        });
                    if (found != function_ids_.end()) {
                        auto receiver_mode = HIRTransferMode::Copy;
                        typed.resolved_call = HIRCallTarget {
                            typed.receiver.has_value() ? HIRCallTarget::Kind::Method
                                                       : HIRCallTarget::Kind::Function,
                            found->second, receiver_mode, { }
                        };
                        const auto inferred = expression_type_arguments_.find(&source);
                        const auto &resolved_arguments = inferred == expression_type_arguments_.end()
                            ? callee.type_arguments
                            : inferred->second;
                        for (const auto &argument : resolved_arguments) {
                            typed.resolved_call->type_arguments.push_back(intern_type(argument));
                        }
                        const auto function = function_sources_.find(found->second);
                        if (function != function_sources_.end()) {
                            if (function->second->receiver.has_value()) {
                                const auto receiver_type = intern_type(
                                    function->second->receiver->type);
                                const auto receiver_kind = program_.types[receiver_type].expression.kind;
                                receiver_mode = receiver_kind == TypeExpr::Kind::Borrow
                                    ? HIRTransferMode::SharedBorrow
                                    : receiver_kind == TypeExpr::Kind::MutableBorrow
                                    ? HIRTransferMode::MutableBorrow
                                    : HIRTransferMode::Move;
                                typed.resolved_call->receiver_mode = receiver_mode;
                            }
                            const std::size_t offset = 1;
                            for (std::size_t index = 0; index < function->second->parameters.size()
                                && index + offset < children.size();
                                ++index) {
                                const auto parameter_type = substitute_type(
                                    function->second->parameters[index].type,
                                    function->second->type_parameters,
                                    resolved_arguments);
                                const auto parameter = intern_type(parameter_type);
                                auto mode = HIRTransferMode::Copy;
                                if (parameter < program_.types.size()) {
                                    const auto kind = program_.types[parameter].expression.kind;
                                    if (kind == TypeExpr::Kind::Borrow)
                                        mode = HIRTransferMode::SharedBorrow;
                                    else if (kind == TypeExpr::Kind::MutableBorrow)
                                        mode = HIRTransferMode::MutableBorrow;
                                    else if (!is_copy_type(parameter))
                                        mode = HIRTransferMode::Move;
                                }
                                typed.arguments.push_back({ children[index + offset], parameter, mode });
                            }
                        }
                    }
                }
            }
        }
        if (typed.kind == HIRExpressionKind::ConstructStruct) {
            const auto type = std::find_if(program_.types.begin(), program_.types.end(),
                [&](const HIRType &candidate) { return candidate.id == typed.type; });
            for (std::size_t index = 0; type != program_.types.end()
                && index < source.names.size() && index < children.size();
                ++index) {
                const auto field = std::find_if(type->fields.begin(), type->fields.end(),
                    [&](const HIRField &candidate) { return candidate.name == source.names[index]; });
                if (field != type->fields.end())
                    typed.field_values.emplace_back(
                        field->declaration, children[index]);
            }
        }
        typed.id = static_cast<NodeId>(program_.expressions.size());
        program_.expressions.push_back(std::move(typed));
        const auto source_id = static_cast<NodeId>(program_.expressions.size() - 1);
        if (expected_type.has_value() && *expected_type < program_.types.size()
            && program_.types[*expected_type].expression.kind == TypeExpr::Kind::Borrow
            && program_.expressions[source_id].category == HIRValueCategory::Location) {
            const auto source_type = program_.expressions[source_id].type;
            if (source_type < program_.types.size()
                && program_.types[source_type].expression.kind == TypeExpr::Kind::MutableBorrow) {
                HIRExpression reborrow;
                reborrow.id = static_cast<NodeId>(program_.expressions.size());
                reborrow.span = program_.expressions[source_id].span;
                reborrow.kind = HIRExpressionKind::BorrowShared;
                reborrow.type = *expected_type;
                reborrow.category = HIRValueCategory::SharedBorrow;
                reborrow.operand = source_id;
                program_.expressions.push_back(std::move(reborrow));
                return static_cast<NodeId>(program_.expressions.size() - 1);
            }
        }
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
        auto type = program_.types[base_type].expression;
        while (type.kind == TypeExpr::Kind::Borrow || type.kind == TypeExpr::Kind::MutableBorrow) {
            type.kind = TypeExpr::Kind::Named;
        }
        for (std::size_t depth = 0; depth < program_.types.size(); ++depth) {
            const auto alias = types_by_name_.find(type.name);
            if (alias == types_by_name_.end())
                break;
            const auto alias_type = program_.declarations[alias->second].type;
            const auto &record = program_.types[alias_type];
            if (record.declaration_kind != TypeDecl::Kind::Alias
                || !record.underlying.has_value())
                break;
            type = program_.types[*record.underlying].expression;
        }
        const auto typed_type = std::find_if(program_.types.begin(), program_.types.end(),
            [&](const HIRType &candidate) {
                return candidate.expression.kind == TypeExpr::Kind::Named
                    && candidate.expression.name == type.name;
            });
        if (typed_type != program_.types.end()) {
            const auto field = std::find_if(typed_type->fields.begin(), typed_type->fields.end(),
                [&](const HIRField &candidate) { return candidate.name == name; });
            if (field != typed_type->fields.end()) {
                return field->declaration;
            }
            const auto variant = std::find_if(typed_type->variants.begin(),
                typed_type->variants.end(), [&](const HIRVariant &candidate) {
                    return candidate.name == name;
                });
            if (variant != typed_type->variants.end()) {
                return variant->declaration;
            }
        }
        const auto method = methods_by_name_.find(type.name + "." + name);
        return method == methods_by_name_.end()
            ? std::nullopt
            : std::optional<DeclarationId> { method->second };
    }

    std::optional<TypeId> variant_payload_type(const TypeExpr &type, const std::string &name)
    {
        const auto found = std::find_if(program_.types.begin(), program_.types.end(),
            [&](const HIRType &candidate) {
                return candidate.expression.kind == TypeExpr::Kind::Named
                    && candidate.expression.name == type.name;
            });
        if (found == program_.types.end()) {
            return std::nullopt;
        }
        const auto variant = std::find_if(found->variants.begin(), found->variants.end(),
            [&](const HIRVariant &candidate) { return candidate.name == name; });
        if (variant == found->variants.end() || !variant->payload.has_value()) {
            return variant == found->variants.end() ? std::nullopt
                                                    : std::optional<TypeId> { };
        }
        if (type.arguments.empty() || found->parameters.empty())
            return variant->payload;
        const auto payload_expression = program_.types[*variant->payload].expression;
        const auto instantiated = substitute_type(payload_expression, found->parameters,
            type.arguments);
        return intern_type(instantiated);
    }

    [[nodiscard]] DeclarationId resolve_variant(const TypeExpr &type, const std::string &name) const
    {
        const auto found = std::find_if(program_.types.begin(), program_.types.end(),
            [&](const HIRType &candidate) {
                return candidate.expression.kind == TypeExpr::Kind::Named
                    && candidate.expression.name == type.name;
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
    const std::unordered_map<const Expr *, HIRValueCategory> &expression_categories,
    const std::unordered_map<const Expr *, std::vector<TypeExpr>> &expression_type_arguments,
    const std::unordered_map<const TypeExpr *, const TypeDecl *> &resolved_type_references)
{
    return HIRBuilder(files, expression_types, expression_categories,
        expression_type_arguments, resolved_type_references)
        .build();
}

HIRVerificationResult verify_hir(const HIRProgram &program)
{
    HIRVerificationResult result;
    const auto fail = [&](std::string message) { result.diagnostics.push_back(std::move(message)); };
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
            if (path.root.kind != HIRLocationRoot::Kind::Indirect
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
            if (argument.value >= program.expressions.size() || !type_exists(argument.parameter_type)) {
                fail("HIR argument has an invalid value or parameter type");
            }
        }
        if (expression.resolved_call.has_value()
            && !function_exists(expression.resolved_call->function)) {
            fail("HIR call has an invalid target");
        }
        if (expression.kind == HIRExpressionKind::Call && expression.resolved_call.has_value()) {
            const auto function = std::find_if(program.functions.begin(), program.functions.end(),
                [&](const HIRFunction &item) {
                    return item.id == expression.resolved_call->function;
                });
            if (function != program.functions.end()) {
                if (expression.arguments.size() != function->parameters.size()) {
                    fail("HIR call argument count does not match its target");
                } else if (function->type_parameters.empty()) {
                    for (std::size_t index = 0; index < expression.arguments.size(); ++index) {
                        const auto &argument = expression.arguments[index];
                        if (argument.parameter_type != function->parameters[index].type) {
                            fail("HIR call argument type does not match its target");
                        }
                    }
                }
            }
        }
        if ((expression.kind == HIRExpressionKind::BorrowShared
                || expression.kind == HIRExpressionKind::BorrowMutable
                || expression.kind == HIRExpressionKind::AddressOf
                || expression.kind == HIRExpressionKind::Drop)
            && (!expression.operand.has_value()
                || *expression.operand >= program.expressions.size())) {
            fail("HIR location operation has no valid operand");
        }
        if (expression.kind == HIRExpressionKind::Read
            && expression.category == HIRValueCategory::Location
            && !expression.location.has_value()) {
            fail("HIR Location expression has no LocationPath");
        }
        if ((expression.kind == HIRExpressionKind::BorrowShared
                || expression.kind == HIRExpressionKind::BorrowMutable
                || expression.kind == HIRExpressionKind::AddressOf
                || expression.kind == HIRExpressionKind::Drop)
            && expression.operand.has_value()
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
            && (!expression.operand.has_value()
                || *expression.operand >= program.expressions.size()
                || expression.arguments.size() != 1
                || expression.arguments.front().value != *expression.operand
                || expression.arguments.front().parameter_type
                    != program.expressions[*expression.operand].type
                || expression.arguments.front().transfer != HIRTransferMode::SharedBorrow)) {
            fail("HIR print has no valid operand");
        }
    }
    for (const auto &function : program.functions) {
        if (!declaration_exists(function.declaration) || !type_exists(function.return_type)) {
            fail("HIR function has an invalid declaration or return type");
        }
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
    const auto same = [](const TypeExpr &left, const TypeExpr &right,
                          const auto &self) -> bool {
        if (left.kind != right.kind || left.arguments.size() != right.arguments.size()) {
            return false;
        }
        if (left.declaration != nullptr || right.declaration != nullptr) {
            if (left.declaration != right.declaration)
                return false;
        } else if (left.name != right.name) {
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
    program.types.push_back({ .id = id, .expression = type, .drop_function = std::nullopt });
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
        type.parameters = source.parameters;
        type.parameter_constraints = source.parameter_constraints;
        type.has_copy_marker = source.has_copy_marker;
        type.underlying = source.underlying;
        type.layout = source.layout;
        type.drop_function = source.drop_function;
        type.declaration_kind = source.declaration_kind;
        type.span = source.span;
        for (const auto &method : source.interface_methods) {
            type.interface_methods.push_back({ method.name, method.parameter_types, method.variadic,
                method.return_type, method.span });
        }
        type.embedded_interfaces = source.embedded_interfaces;
        for (const auto &field : source.fields) {
            type.fields.push_back({ field.declaration, field.name, field.type,
                field.is_private, field.span });
        }
        for (const auto &variant : source.variants) {
            type.variants.push_back({ variant.declaration, variant.name, variant.payload,
                variant.is_private, variant.span });
        }
        result.types.push_back(std::move(type));
    }
    result.declarations.reserve(program.declarations.size());
    for (const auto &source : program.declarations) {
        result.declarations.push_back({ source.id,
            static_cast<MirDeclarationKind>(source.kind), source.name, source.file_index,
            source.parent, source.type, source.span });
    }
    for (const auto &function : program.functions) {
        auto lowered = FunctionLowerer(program, function).lower();
        lowered.type_parameters = function.type_parameters;
        lowered.type_parameter_constraints = function.type_parameter_constraints;
        const auto materialize = [&](SlotId base_id, TypeId type_id,
                                     const auto &self, std::unordered_set<TypeId> &visiting) -> void {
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
                projections.push_back({ LocationProjection::Kind::Field, field.declaration });
                auto found = std::find_if(lowered.slots.begin(), lowered.slots.end(),
                    [&](const MirSlot &candidate) {
                        return candidate.root_kind == base.root_kind
                            && candidate.root_declaration == base.root_declaration
                            && candidate.projections.size() == projections.size()
                            && std::equal(candidate.projections.begin(), candidate.projections.end(),
                                projections.begin(), [](const LocationProjection &left, const LocationProjection &right) {
                                    return left.kind == right.kind
                                        && left.declaration == right.declaration;
                                });
                    });
                SlotId field_slot;
                if (found == lowered.slots.end()) {
                    field_slot = static_cast<SlotId>(lowered.slots.size());
                    lowered.slots.push_back({ .id = field_slot,
                        .root_kind = base.root_kind,
                        .root_declaration = base.root_declaration,
                        .type = field.type,
                        .projections = std::move(projections),
                        .scope_depth = base.scope_depth,
                        .raw_pointer_value = base.raw_pointer_value,
                        .span = field.span,
                        .storage = base.storage });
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

MirVerificationResult MirVerifier::verify(const MirProgram &program) const
{
    MirVerificationResult result;
    std::unordered_set<FunctionId> function_ids;
    const auto diagnose = [&](FunctionId function, BlockId block, SourceSpan span,
                              std::string message) {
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
        std::unordered_set<BlockId> block_ids;
        std::unordered_set<EdgeId> edge_ids;
        std::unordered_set<NodeId> instruction_ids;
        std::unordered_set<SlotId> slot_ids;
        std::unordered_set<ValueId> value_ids;
        std::unordered_map<ValueId, TypeId> value_types;
        std::unordered_map<ValueId, std::pair<BlockId, std::size_t>> value_definitions;
        std::unordered_map<BlockId, std::size_t> block_indices;
        std::unordered_map<BlockId, std::vector<BlockId>> predecessors;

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
                diagnose(function.id, 0, slot.span,
                    "MIR slot identifiers must be dense and ordered");
            if (slot.type >= program.types.size()) {
                diagnose(function.id, 0, slot.span, "MIR slot has an unknown type");
            }
        }
        for (const auto &block : function.blocks) {
            for (const auto &parameter : block.parameters) {
                if (parameter.type >= program.types.size()) {
                    diagnose(function.id, block.id, { },
                        "MIR block parameter has an unknown type");
                }
                if (!value_ids.insert(parameter.value).second) {
                    diagnose(function.id, block.id, { },
                        "duplicate MIR value definition");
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
            for (std::size_t instruction_index = 0;
                instruction_index < block.instructions.size(); ++instruction_index) {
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
                if (instruction.result.has_value()) {
                    if (!value_ids.insert(*instruction.result).second) {
                        diagnose(function.id, block.id, instruction.span,
                            "duplicate MIR value definition");
                    } else {
                        value_definitions.emplace(*instruction.result,
                            std::pair { block.id, instruction_index });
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
        const auto type_name = [&](TypeId id) -> std::string {
            if (id >= program.types.size())
                return "<unknown>";
            const auto &expression = program.types[id].expression;
            std::string result;
            switch (expression.kind) {
            case TypeExpr::Kind::Pointer:
                result = "*";
                break;
            case TypeExpr::Kind::Borrow:
                result = "&";
                break;
            case TypeExpr::Kind::MutableBorrow:
                result = "&mut ";
                break;
            case TypeExpr::Kind::Unit:
                return "()";
            case TypeExpr::Kind::Never:
                return "Never";
            case TypeExpr::Kind::Named:
                break;
            }
            result += expression.name;
            return result;
        };
        const auto equivalent_expression = [](const TypeExpr &left, const TypeExpr &right,
                                               const auto &self) -> bool {
            if (left.kind != right.kind || left.name != right.name
                || left.arguments.size() != right.arguments.size())
                return false;
            for (std::size_t index = 0; index < left.arguments.size(); ++index) {
                if (!self(left.arguments[index], right.arguments[index], self))
                    return false;
            }
            return true;
        };
        const auto types_match = [&](TypeId left, TypeId right) {
            return left < program.types.size() && right < program.types.size()
                && equivalent_expression(program.types[left].expression,
                    program.types[right].expression, equivalent_expression);
        };
        const auto substitute_generic = [&](const TypeExpr &type, const MirFunction &callee,
                                            const std::vector<TypeId> &arguments,
                                            const auto &self) -> TypeExpr {
            const auto found = std::find(callee.type_parameters.begin(),
                callee.type_parameters.end(), type.name);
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
        const auto validate_value_type = [&](FunctionId owner, BlockId block, SourceSpan span,
                                             ValueId value, TypeId expected, std::string_view context) {
            const auto actual = value_type(value);
            if (actual.has_value() && !types_match(*actual, expected)) {
                diagnose(owner, block, span, "MIR " + std::string(context) + " has type `" + type_name(*actual) + "` but requires `" + type_name(expected) + "`");
            }
        };
        for (const auto &block : function.blocks) {
            for (const auto &instruction : block.instructions) {
                if (instruction.opcode == MirOpcode::Print
                    && instruction.print_type.has_value()
                    && *instruction.print_type < program.types.size()) {
                    const auto actual = !instruction.slots.empty()
                        ? slot_type(instruction.slots.front())
                        : !instruction.operands.empty()
                        ? value_type(instruction.operands.front())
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
                            || instruction.opcode == MirOpcode::RawWrite)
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
                            const auto field = std::find_if(fields.begin(), fields.end(),
                                [&](const MirField &candidate) {
                                    return candidate.declaration == instruction.members[index];
                                });
                            if (field != fields.end()) {
                                validate_value_type(function.id, block.id, instruction.span,
                                    instruction.operands[index], field->type, "structure field operand");
                            }
                        }
                    }
                }
                if (instruction.opcode == MirOpcode::ConstructEnum
                    && instruction.variant.has_value() && !instruction.operands.empty()
                    && instruction.type < program.types.size()) {
                    const auto &enum_type = program.types[instruction.type];
                    const auto item = std::find_if(enum_type.variants.begin(), enum_type.variants.end(),
                        [&](const MirVariant &candidate) {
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
                    const auto callee = std::find_if(program.functions.begin(), program.functions.end(),
                        [&](const MirFunction &candidate) { return candidate.id == *instruction.callee; });
                    if (callee != program.functions.end()) {
                        for (std::size_t index = 0; index < instruction.operands.size()
                            && index < callee->parameter_slots.size();
                            ++index) {
                            const auto parameter_type = callee->parameter_slots[index] < callee->slots.size()
                                ? std::optional<TypeId> { callee->slots[callee->parameter_slots[index]].type }
                                : std::nullopt;
                            if (parameter_type.has_value()) {
                                const auto expected = callee->type_parameters.empty()
                                    ? program.types[*parameter_type].expression
                                    : substitute_generic(program.types[*parameter_type].expression,
                                          *callee, instruction.type_arguments, substitute_generic);
                                const auto actual = value_type(instruction.operands[index]);
                                if (actual.has_value() && !equivalent_expression(program.types[*actual].expression, expected, equivalent_expression)) {
                                    diagnose(function.id, block.id, instruction.span,
                                        "MIR call argument type does not match instantiated callee `"
                                            + callee->name + "` parameter " + std::to_string(index)
                                            + " (actual `" + type_name(*actual) + "`, expected `"
                                            + expected.name + "`)");
                                }
                            }
                        }
                        const auto expected_return = callee->type_parameters.empty()
                            ? program.types[callee->return_type].expression
                            : substitute_generic(program.types[callee->return_type].expression, *callee,
                                  instruction.type_arguments, substitute_generic);
                        if (instruction.type >= program.types.size()
                            || !equivalent_expression(program.types[instruction.type].expression,
                                expected_return, equivalent_expression)) {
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
                return type < program.types.size()
                    && program.types[type].layout.has_value()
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
                if (function.return_type < program.types.size()
                    && program.types[function.return_type].expression.kind != TypeExpr::Kind::Unit) {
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
                        for (std::size_t argument = 0; argument < edge.arguments.size(); ++argument) {
                            const auto found = value_types.find(edge.arguments[argument]);
                            if (found != value_types.end()
                                && found->second != target->parameters[argument].type) {
                                diagnose(function.id, block.id, edge.span,
                                    "MIR edge argument type does not match its block parameter");
                            }
                        }
                    }
                }
                if (edge.cleanup_block.has_value()) {
                    const auto cleanup = std::find_if(function.cleanup_blocks.begin(),
                        function.cleanup_blocks.end(), [&](const MirCleanupBlock &candidate) {
                            return candidate.id == *edge.cleanup_block;
                        });
                    if (cleanup == function.cleanup_blocks.end()
                        || cleanup->source_edge != edge.id) {
                        diagnose(function.id, block.id, edge.span,
                            "MIR edge refers to an invalid cleanup block");
                    }
                }
            }
            if (terminator.cleanup_block.has_value()
                && std::none_of(function.cleanup_blocks.begin(), function.cleanup_blocks.end(),
                    [&](const MirCleanupBlock &candidate) {
                        return candidate.id == *terminator.cleanup_block;
                    })) {
                diagnose(function.id, block.id, terminator.span,
                    "MIR terminator refers to an unknown cleanup block");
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
            if (terminator.kind == MirTerminatorKind::Branch
                && terminator.successors.size() != 1) {
                diagnose(function.id, block.id, terminator.span, "MIR branch must have one successor");
            }
            if (terminator.kind == MirTerminatorKind::Branch
                && terminator.successors.size() == 1
                && (terminator.successors.front().kind == MirEdgeKind::True
                    || terminator.successors.front().kind == MirEdgeKind::False
                    || terminator.successors.front().kind == MirEdgeKind::Variant)) {
                diagnose(function.id, block.id, terminator.span,
                    "unconditional MIR branch has an invalid edge kind");
            }
            if (terminator.kind == MirTerminatorKind::Switch
                && terminator.successors.empty()) {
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
            if (terminator.kind == MirTerminatorKind::Panic
                && !terminator.successors.empty()) {
                diagnose(function.id, block.id, terminator.span,
                    "MIR panic cannot have successors");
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
            dominators[i] = id == 0 || !reachable.contains(id)
                ? std::unordered_set<BlockId> { id }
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

        const auto check_use = [&](ValueId value, BlockId use_block,
                                   std::size_t use_index, SourceSpan span) {
            const auto definition = value_definitions.find(value);
            if (definition == value_definitions.end()) {
                diagnose(function.id, use_block, span, "MIR instruction uses an undefined value");
                return;
            }
            const auto def_block = definition->second.first;
            const auto def_index = definition->second.second;
            if (def_block == use_block) {
                if (def_index != std::numeric_limits<std::size_t>::max()
                    && def_index >= use_index)
                    diagnose(function.id, use_block, span,
                        "MIR value is used before its definition");
            } else {
                const auto index = block_indices.find(use_block);
                if (index == block_indices.end() || !dominators[index->second].contains(def_block)) {
                    diagnose(function.id, use_block, span,
                        "MIR value definition does not dominate its use");
                }
            }
        };
        for (const auto &block : function.blocks) {
            for (std::size_t i = 0; i < block.instructions.size(); ++i) {
                const auto &instruction = block.instructions[i];
                for (const auto operand : instruction.operands)
                    check_use(operand, block.id, i,
                        instruction.span);
                if (instruction.callee.has_value() && !function_ids.contains(*instruction.callee)) {
                    diagnose(function.id, block.id, instruction.span,
                        "MIR call refers to an unknown function");
                }
                if (instruction.opcode == MirOpcode::Call && instruction.callee.has_value()) {
                    const auto callee = std::find_if(program.functions.begin(), program.functions.end(),
                        [&](const MirFunction &candidate) { return candidate.id == *instruction.callee; });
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

        std::unordered_set<std::uint32_t> cleanup_ids;
        for (const auto &cleanup : function.cleanup_blocks) {
            if (!cleanup_ids.insert(cleanup.id).second) {
                diagnose(function.id, 0, { }, "duplicate cleanup block identifier");
            }
            for (const auto &action : cleanup.actions) {
                if (action.slot >= function.slots.size())
                    diagnose(function.id, 0, action.span,
                        "cleanup action refers to an unknown Slot");
                if (action.kind == MirCleanupAction::Kind::InvokeUserDrop
                    && (!action.callee.has_value() || !function_ids.contains(*action.callee))) {
                    diagnose(function.id, 0, action.span,
                        "cleanup action refers to an unknown Drop function");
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
        std::unordered_set<ValueId> loan_ids;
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
        const auto project_type = [&](TypeId root,
                                      const std::vector<LocationProjection> &projections)
            -> std::optional<TypeId> {
            TypeId current = root;
            while (current < program.types.size()
                && (program.types[current].expression.kind == TypeExpr::Kind::Borrow
                    || program.types[current].expression.kind == TypeExpr::Kind::MutableBorrow
                    || program.types[current].expression.kind == TypeExpr::Kind::Pointer)) {
                const auto &source = program.types[current].expression;
                const auto found = std::find_if(program.types.begin(), program.types.end(),
                    [&](const MirType &type) {
                        return type.expression.kind == TypeExpr::Kind::Named
                            && type.expression.name == source.name
                            && type.expression.arguments.size() == source.arguments.size();
                    });
                if (found == program.types.end())
                    break;
                current = found->id;
            }
            const auto resolve_named = [&](TypeId id) -> TypeId {
                if (id >= program.types.size())
                    return id;
                const auto &expression = program.types[id].expression;
                const auto same_type = [&](const TypeExpr &left, const TypeExpr &right,
                                           const auto &self) -> bool {
                    if (left.kind != right.kind || left.name != right.name
                        || left.arguments.size() != right.arguments.size())
                        return false;
                    for (std::size_t index = 0; index < left.arguments.size(); ++index) {
                        if (!self(left.arguments[index], right.arguments[index], self))
                            return false;
                    }
                    return true;
                };
                const auto found = std::find_if(program.types.begin(), program.types.end(),
                    [&](const MirType &candidate) {
                        return same_type(candidate.expression, expression, same_type);
                    });
                return found == program.types.end() ? id : found->id;
            };
            for (const auto &projection : projections) {
                if (current >= program.types.size())
                    return std::nullopt;
                const auto &type = program.types[current];
                if (projection.kind == LocationProjection::Kind::Field) {
                    const auto field = std::find_if(type.fields.begin(), type.fields.end(),
                        [&](const MirField &candidate) {
                            return candidate.declaration == projection.declaration;
                        });
                    if (field == type.fields.end())
                        return std::nullopt;
                    current = resolve_named(field->type);
                } else if (projection.kind == LocationProjection::Kind::EnumPayload) {
                    const auto variant = std::find_if(type.variants.begin(), type.variants.end(),
                        [&](const MirVariant &candidate) {
                            return candidate.declaration == projection.declaration;
                        });
                    if (variant == type.variants.end() || !variant->payload.has_value()) {
                        return std::nullopt;
                    }
                    current = resolve_named(*variant->payload);
                } else {
                    return std::nullopt;
                }
            }
            return current;
        };
        const auto is_symbolic_type = [&](TypeId type) {
            if (type >= program.types.size())
                return false;
            const auto &expression = program.types[type].expression;
            return expression.kind == TypeExpr::Kind::Named
                && std::find(function.type_parameters.begin(), function.type_parameters.end(),
                       expression.name)
                != function.type_parameters.end();
        };
        for (const auto &entry : function.dependency_summary) {
            if (!is_symbolic_type(function.return_type)
                && !project_type(function.return_type, entry.result_projections).has_value()) {
                diagnose(function.id, "dependency summary result projection is invalid for the return type");
            }
            for (const auto &source : entry.sources) {
                if (source.parameter >= function.parameter_slots.size()) {
                    diagnose(function.id, "dependency summary refers to an unknown parameter");
                    continue;
                }
                const auto parameter_slot = function.parameter_slots[source.parameter];
                if (parameter_slot >= function.slots.size()
                    || (!is_symbolic_type(function.slots[parameter_slot].type)
                        && !project_type(function.slots[parameter_slot].type,
                            source.projections)
                            .has_value())) {
                    diagnose(function.id, "dependency summary source projection is invalid for the parameter type");
                }
                BlockId current = 0;
                bool valid_guard = true;
                for (const auto edge_id : source.guard_edges) {
                    const auto edge = edges.find(edge_id);
                    if (edge == edges.end() || edge->second.first != current) {
                        valid_guard = false;
                        break;
                    }
                    current = edge->second.second;
                }
                if (valid_guard && !source.guard_edges.empty()) {
                    const auto exit = std::find_if(function.blocks.begin(), function.blocks.end(),
                        [&](const MirBlock &block) { return block.id == current; });
                    valid_guard = exit != function.blocks.end() && exit->terminator.has_value()
                        && exit->terminator->kind == MirTerminatorKind::Return;
                }
                if (!valid_guard) {
                    diagnose(function.id, "dependency summary contains an invalid return guard path");
                }
            }
        }
        for (const auto &loan : function.loans)
            loan_ids.insert(loan.value);
        for (const auto &loan : function.loans) {
            if (loan.source >= function.slots.size()) {
                diagnose(function.id, "Borrow fact refers to an unknown source Slot");
            }
            for (const auto dependency : loan.dependencies) {
                if (dependency >= function.slots.size()) {
                    diagnose(function.id, "Borrow fact refers to an unknown dependency Slot");
                }
            }
            if (loan.definition.has_value() && !block_ids.contains(loan.definition->first)) {
                diagnose(function.id, "Borrow fact has an unknown definition block");
            }
            if (loan.last_use.has_value() && !block_ids.contains(loan.last_use->first)) {
                diagnose(function.id, "Borrow fact has an unknown last-use block");
            }
            for (const auto value : loan.loan_set) {
                if (!loan_ids.contains(value)) {
                    diagnose(function.id, "Borrow fact refers to an unknown loan value");
                }
            }
        }
        for (const auto &cleanup : function.cleanup_blocks) {
            if (cleanup.continuation.has_value()) {
                const auto found = std::find_if(function.blocks.begin(), function.blocks.end(),
                    [&](const MirBlock &block) { return block.id == *cleanup.continuation; });
                if (found == function.blocks.end()) {
                    diagnose(function.id, "cleanup block refers to an unknown continuation");
                }
            }
            for (const auto &action : cleanup.actions) {
                if (action.slot >= function.slots.size()) {
                    diagnose(function.id, "cleanup action refers to an unknown Slot");
                }
                if (action.callee.has_value() && !function_ids.contains(*action.callee)) {
                    diagnose(function.id, "cleanup action refers to an unknown function");
                }
            }
        }
        if (concrete) {
            for (const auto &properties : function.symbolic_type_properties) {
                if (properties.predicate.has_value()
                    || properties.copy == MirPropertyKnowledge::RequiresConstraint
                    || properties.copy == MirPropertyKnowledge::Unknown
                    || properties.drop == MirPropertyKnowledge::RequiresConstraint
                    || properties.drop == MirPropertyKnowledge::Unknown) {
                    diagnose(function.id, "concrete MIR contains unresolved symbolic type properties");
                }
            }
            for (const auto &block : function.blocks) {
                for (const auto &instruction : block.instructions) {
                    if (!instruction.type_arguments.empty()) {
                        diagnose(function.id, "concrete MIR contains unresolved type arguments");
                    }
                }
            }
        }
    }
    return result;
}

EffectAnalysisResult DropEffectAnalyzer::analyze(MirProgram &program) const
{
    constexpr auto bit = [](Effect effect) {
        return static_cast<std::uint32_t>(effect);
    };
    constexpr auto forbidden = bit(Effect::Alloc) | bit(Effect::MoveOwned)
        | bit(Effect::DropOwned) | bit(Effect::UnsafeDeref) | bit(Effect::Block)
        | bit(Effect::Spawn) | bit(Effect::Fatal);
    const auto owned_type = [&](TypeId type_id, const auto &self,
                                std::unordered_set<TypeId> &visiting) -> bool {
        if (type_id >= program.types.size() || !visiting.insert(type_id).second)
            return false;
        const auto &type = program.types[type_id];
        if (type.expression.kind == TypeExpr::Kind::MutableBorrow)
            return false;
        if (type.expression.kind != TypeExpr::Kind::Named)
            return false;
        if (type_id < program.types.size()
            && program.types[type_id].layout.has_value()
            && !program.types[type_id].layout->sequence_view)
            return false;
        if (type.underlying.has_value())
            return self(*type.underlying, self, visiting);
        return true;
    };
    const auto is_owned = [&](TypeId type_id) {
        std::unordered_set<TypeId> visiting;
        return owned_type(type_id, owned_type, visiting);
    };

    std::unordered_map<FunctionId, std::size_t> index_by_id;
    for (std::size_t i = 0; i < program.functions.size(); ++i) {
        index_by_id.emplace(program.functions[i].id, i);
    }
    std::vector<std::uint32_t> direct(program.functions.size(), 0);
    std::vector<std::unordered_set<std::size_t>> calls(program.functions.size());
    std::unordered_set<FunctionId> drop_functions;
    for (const auto &type : program.types) {
        if (type.drop_function.has_value())
            drop_functions.insert(*type.drop_function);
    }

    for (std::size_t i = 0; i < program.functions.size(); ++i) {
        auto &function = program.functions[i];
        for (auto &block : function.blocks) {
            for (auto &instruction : block.instructions) {
                switch (instruction.opcode) {
                case MirOpcode::Allocate:
                    direct[i] |= bit(Effect::Alloc);
                    instruction.effects |= bit(Effect::Alloc);
                    break;
                case MirOpcode::Move:
                    if (is_owned(instruction.type)) {
                        direct[i] |= bit(Effect::MoveOwned);
                        instruction.effects |= bit(Effect::MoveOwned);
                    }
                    break;
                case MirOpcode::Drop:
                case MirOpcode::Release:
                    direct[i] |= bit(Effect::DropOwned);
                    instruction.effects |= bit(Effect::DropOwned);
                    break;
                case MirOpcode::RawRead:
                case MirOpcode::RawWrite:
                    direct[i] |= bit(Effect::UnsafeDeref);
                    instruction.effects |= bit(Effect::UnsafeDeref);
                    break;
                case MirOpcode::Call:
                    if (instruction.callee.has_value()) {
                        if (const auto found = index_by_id.find(*instruction.callee);
                            found != index_by_id.end())
                            calls[i].insert(found->second);
                    }
                    break;
                case MirOpcode::Print:
                    direct[i] |= bit(Effect::Block);
                    instruction.effects |= bit(Effect::Block);
                    break;
                default:
                    break;
                }
            }
            if (block.terminator.has_value()
                && block.terminator->kind == MirTerminatorKind::Panic) {
                direct[i] |= bit(Effect::Fatal);
            }
        }
        for (auto &mutable_cleanup : function.cleanup_blocks) {
            for (const auto &action : mutable_cleanup.actions) {
                if (action.kind == MirCleanupAction::Kind::DestroyOwnedFields
                    || action.kind == MirCleanupAction::Kind::ReleaseStorage) {
                    direct[i] |= bit(Effect::DropOwned);
                    mutable_cleanup.effects |= bit(Effect::DropOwned);
                }
                if (action.kind == MirCleanupAction::Kind::InvokeUserDrop
                    && action.callee.has_value()) {
                    if (const auto found = index_by_id.find(*action.callee);
                        found != index_by_id.end()) {
                        calls[i].insert(found->second);
                    }
                }
            }
        }
    }

    auto effects = direct;
    bool changed = true;
    while (changed) {
        changed = false;
        for (std::size_t i = 0; i < program.functions.size(); ++i) {
            auto summary = direct[i];
            for (const auto callee : calls[i])
                summary |= effects[callee];
            if (summary != effects[i]) {
                effects[i] = summary;
                changed = true;
            }
        }
    }

    EffectAnalysisResult result;
    for (std::size_t i = 0; i < program.functions.size(); ++i) {
        program.functions[i].effects = effects[i];
        for (auto &block : program.functions[i].blocks) {
            for (auto &instruction : block.instructions) {
                if (instruction.opcode == MirOpcode::Call && instruction.callee.has_value()) {
                    const auto found = index_by_id.find(*instruction.callee);
                    if (found != index_by_id.end())
                        instruction.effects |= effects[found->second];
                }
            }
        }
        for (auto &cleanup : program.functions[i].cleanup_blocks) {
            for (const auto &action : cleanup.actions) {
                if (action.callee.has_value()) {
                    const auto found = index_by_id.find(*action.callee);
                    if (found != index_by_id.end())
                        cleanup.effects |= effects[found->second];
                }
            }
        }
        result.summaries.push_back({ program.functions[i].id, effects[i] });
    }

    std::vector<std::uint8_t> color(program.functions.size(), 0);
    std::function<bool(std::size_t)> has_drop_cycle = [&](std::size_t function) {
        if (color[function] == 1)
            return true;
        if (color[function] == 2)
            return false;
        color[function] = 1;
        for (const auto callee : calls[function]) {
            if (has_drop_cycle(callee))
                return true;
        }
        color[function] = 2;
        return false;
    };

    for (std::size_t i = 0; i < program.functions.size(); ++i) {
        if (!drop_functions.contains(program.functions[i].id))
            continue;
        if ((effects[i] & forbidden) != 0) {
            result.diagnostics.push_back({ program.functions[i].id, { },
                "Drop method has forbidden transitive effects" });
        }
        std::fill(color.begin(), color.end(), 0);
        if (has_drop_cycle(i)) {
            result.diagnostics.push_back({ program.functions[i].id, { },
                "Drop call graph contains a cycle" });
        }
    }
    return result;
}

} // namespace ryo::compiler
