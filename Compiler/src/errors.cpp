#include <ryo/compiler/control_flow.hpp>
#include <ryo/compiler/ir.hpp>

#include <algorithm>
#include <cassert>
#include <limits>
#include <map>
#include <ranges>
#include <set>
#include <utility>

namespace ryo::compiler {
namespace {

struct ErrorOperation {
    TypeId effect;
    std::string name;
    std::vector<GenericArgument> arguments;
    std::vector<TypeId> parameters;
    TypeId payload = 0;
    DeclarationId variant = 0;
};

// This pass runs after monomorphization. Operation identity includes both the
// effect instantiation and operation arguments, including variadic arities.
class ErrorLowering {
public:
    explicit ErrorLowering(MirProgram &program)
        : program_(program)
    {
        for (const auto &declaration : program.declarations)
            next_declaration_ = std::max(next_declaration_, declaration.id + 1);
    }

    void run();

private:
    MirProgram &program_;
    DeclarationId next_declaration_ = 0;
    SymbolId next_symbol_ = std::numeric_limits<SymbolId>::max();
    TypeId error_type_ = 0;
    TypeId bool_type_ = 0;
    TypeId location_type_ = 0;
    std::vector<ErrorOperation> operations_;
    std::map<TypeId, TypeId> result_types_;
    std::set<FunctionId> wrapped_;
    void clear_lowering_state()
    {
        for (auto &function : program_.functions) {
            std::set<NodeId> catches;
            for (const auto &block : function.blocks)
                for (const auto &instruction : block.instructions)
                    if (instruction.opcode == MirOpcode::Catch)
                        catches.insert(*instruction.handler_scope);
            for (auto &block : function.blocks) {
                std::erase_if(block.instructions,
                    [](const auto &instruction) { return instruction.opcode == MirOpcode::Catch; });
                for (auto &instruction : block.instructions)
                    std::erase_if(instruction.handler_scopes,
                        [&](auto scope) { return catches.contains(scope); });
            }
            for (auto &cleanup : function.cleanups) {
                cleanup.action.reset();
                std::erase_if(
                    cleanup.handler_scopes, [&](auto scope) { return catches.contains(scope); });
            }
        }
    }

    [[nodiscard]] bool is_error(TypeId type) const
    {
        return program_.types.records[program_.types.resolve_alias(type)].effect_kind
            == HIRType::EffectKind::Error;
    }

    [[nodiscard]] bool raises(const MirInstruction &instruction) const
    {
        return instruction.opcode == MirOpcode::Perform && instruction.effect_type
            && is_error(*instruction.effect_type);
    }

    [[nodiscard]] static bool matches(const ErrorOperation &operation, const ErrorPattern &pattern);

    TypeId tuple(const std::vector<TypeId> &elements)
    {
        HIRType type;
        type.kind = HIRType::Kind::Tuple;
        for (const auto element : elements)
            type.arguments.emplace_back(element);
        return program_.types.intern(std::move(type));
    }

    TypeId enumeration(std::string name, std::vector<HIRVariant> variants)
    {
        HIRType type;
        type.name = std::move(name);
        type.symbol = next_symbol_--;
        type.declaration = next_declaration_++;
        type.declaration_kind = TypeDecl::Kind::Enum;
        type.definition_complete = true;
        type.variants = std::move(variants);
        return program_.types.define(std::move(type));
    }

    TypeId result_type(TypeId value)
    {
        if (const auto found = result_types_.find(value); found != result_types_.end())
            return found->second;
        const auto success = next_declaration_++;
        const auto error = next_declaration_++;
        const auto payload = program_.types.records[program_.types.resolve_alias(value)].kind
                == HIRType::Kind::Never
            ? std::nullopt
            : std::optional { value };
        const auto result = enumeration("error$result$" + std::to_string(value),
            { { success, "success", payload, { } }, { error, "error", error_type_, { } } });
        result_types_.emplace(value, result);
        program_.error_results.emplace(result, MirProgram::ErrorResult { value, success, error });
        program_.error_result_types.emplace(value, result);
        return result;
    }

    [[nodiscard]] const ErrorOperation &operation(const MirInstruction &instruction) const
    {
        return *std::ranges::find_if(operations_, [&](const auto &candidate) {
            return candidate.effect == instruction.effect_type
                && candidate.name == instruction.effect_operation
                && candidate.arguments == instruction.generic_arguments;
        });
    }

    class FunctionLowering;
};

class ErrorLowering::FunctionLowering {
public:
    FunctionLowering(ErrorLowering &owner, MirFunction &function)
        : owner_(owner)
        , function_(function)
    {
        for (const auto &slot : function.slots)
            if (slot.root_kind == LocationRootKind::Temporary)
                next_temporary_ = std::min(next_temporary_, slot.root_declaration - 1);
        std::size_t block_index = 0;
        for (const auto &block : function.blocks) {
            block_positions_.emplace(block.id, block_index++);
            next_block_ = std::max(next_block_, block.id + 1);
            for (const auto &parameter : block.parameters) {
                next_value_ = std::max(next_value_, parameter.value + 1);
                values_.emplace(parameter.value, parameter.type);
            }
            for (const auto &instruction : block.instructions) {
                next_instruction_ = std::max(next_instruction_, instruction.id + 1);
                if (instruction.result) {
                    next_value_ = std::max(next_value_, *instruction.result + 1);
                    values_.emplace(*instruction.result, instruction.type);
                }
            }
            if (block.terminator)
                for (const auto &edge : block.terminator->successors)
                    next_edge_ = std::max(next_edge_, edge.id + 1);
        }
        error_slot_ = slot(owner.error_type_);
    }

    void run();

private:
    friend struct ryo::compiler::MirCleanupLowering;

    ErrorLowering &owner_;
    MirFunction &function_;
    BlockId next_block_ = 0;
    NodeId next_instruction_ = 0;
    ValueId next_value_ = 0;
    EdgeId next_edge_ = 0;
    DeclarationId next_temporary_ = std::numeric_limits<DeclarationId>::max();
    std::map<BlockId, std::size_t> block_positions_;
    BlockId current_ = 0;
    SlotId error_slot_ = 0;
    SourceSpan span_;
    std::string source_location_;
    ScopeId scope_ = 0;
    std::map<ValueId, TypeId> values_;
    struct Region {
        enum class Kind { Catch, Effect } kind = Kind::Catch;
        MirInstruction begin;
        SlotId result = 0;
        BlockId join = 0;
    };
    std::map<NodeId, Region> regions_;
    std::map<std::vector<NodeId>, BlockId> routes_;
    std::map<std::pair<std::vector<NodeId>, DeclarationId>, BlockId> direct_routes_;
    std::map<SlotId, MirInstruction> cleanup_actions_;

    void prepare_cleanups()
    {
        for (const auto &cleanup : function_.cleanups) {
            if (cleanup.panic || !cleanup.action)
                continue;
            for (const auto &candidate : function_.blocks) {
                const auto action = std::ranges::find(
                    candidate.instructions, *cleanup.action, &MirInstruction::id);
                if (action != candidate.instructions.end()) {
                    cleanup_actions_.emplace(cleanup.pending, *action);
                    break;
                }
            }
        }
    }

    MirBlock &block(BlockId id)
    {
        const auto found = block_positions_.find(id);
        assert(found != block_positions_.end());
        return function_.blocks[found->second];
    }

    BlockId new_block()
    {
        const auto id = next_block_++;
        MirBlock block;
        block.id = id;
        block.span = span_;
        block_positions_.emplace(id, function_.blocks.size());
        function_.blocks.push_back(std::move(block));
        return id;
    }

    SlotId slot(TypeId type)
    {
        MirSlot slot;
        slot.id = static_cast<SlotId>(function_.slots.size());
        slot.root_kind = LocationRootKind::Temporary;
        slot.root_declaration = next_temporary_--;
        slot.type = type;
        slot.scope = 0;
        slot.span = span_;
        function_.slots.push_back(slot);
        return slot.id;
    }

    SlotId project(SlotId base, TypeId type, LocationProjection::Kind kind, DeclarationId member)
    {
        auto projection = function_.slots[base];
        projection.id = static_cast<SlotId>(function_.slots.size());
        projection.type = type;
        projection.projections.push_back({ kind, member, std::nullopt });
        function_.slots.push_back(std::move(projection));
        return function_.slots.back().id;
    }

    ValueId emit(MirInstruction instruction)
    {
        instruction.id = next_instruction_++;
        instruction.scope = scope_;
        instruction.span = span_;
        if (!instruction.result)
            instruction.result = next_value_++;
        const auto value = *instruction.result;
        values_[value] = instruction.type;
        block(current_).instructions.push_back(std::move(instruction));
        return value;
    }

    ValueId emit(MirOpcode opcode, TypeId type, std::vector<ValueId> operands = { })
    {
        MirInstruction instruction;
        instruction.opcode = opcode;
        instruction.type = type;
        instruction.operands = std::move(operands);
        return emit(std::move(instruction));
    }

    MirBlock &cleanup_block() { return block(current_); }

    ValueId cleanup_instruction(MirInstruction instruction, bool has_result)
    {
        const auto value = emit(std::move(instruction));
        if (!has_result)
            block(current_).instructions.back().result.reset();
        return value;
    }

    void store(SlotId slot, ValueId value)
    {
        MirInstruction instruction;
        instruction.opcode = MirOpcode::Initialize;
        instruction.type = function_.slots[slot].type;
        instruction.destination = slot;
        instruction.operands = { value };
        emit(std::move(instruction));
        block(current_).instructions.back().result.reset();
    }

    ValueId read(SlotId slot, std::optional<ValueId> result = std::nullopt)
    {
        MirInstruction instruction;
        instruction.opcode = MirOpcode::Read;
        instruction.type = function_.slots[slot].type;
        instruction.slots = { slot };
        instruction.result = result;
        return emit(std::move(instruction));
    }

    ValueId construct(TypeId type, DeclarationId variant, std::vector<ValueId> payload)
    {
        MirInstruction instruction;
        instruction.opcode = MirOpcode::ConstructEnum;
        instruction.type = type;
        instruction.variant = variant;
        instruction.operands = std::move(payload);
        return emit(std::move(instruction));
    }

    MirEdge edge(BlockId target, std::optional<DeclarationId> variant = std::nullopt)
    {
        MirEdge edge;
        edge.id = next_edge_++;
        edge.target = target;
        edge.kind = variant ? MirEdgeKind::Variant : MirEdgeKind::Normal;
        edge.variant = variant;
        edge.span = span_;
        return edge;
    }

    void branch(BlockId target, std::vector<ValueId> arguments = { })
    {
        auto successor = edge(target);
        successor.arguments = std::move(arguments);
        block(current_).terminator
            = MirTerminator { MirTerminatorKind::Branch, { }, { std::move(successor) }, span_ };
    }

    ValueId payload(SlotId source, TypeId type, DeclarationId variant,
        std::optional<ValueId> result = std::nullopt)
    {
        return read(project(source, type, LocationProjection::Kind::EnumPayload, variant), result);
    }

    ValueId success(TypeId type, std::optional<ValueId> value)
    {
        const auto result = owner_.result_type(type);
        const auto layout = owner_.program_.error_results.at(result);
        if (!value && owner_.program_.types.records[result].variants.front().payload)
            value = emit(MirOpcode::Constant, type);
        return construct(
            result, layout.success, value ? std::vector { *value } : std::vector<ValueId> { });
    }

    void unwrap(ValueId result, TypeId type, const std::vector<NodeId> &scopes,
        std::optional<ValueId> destination)
    {
        const auto result_type = owner_.result_type(type);
        const auto layout = owner_.program_.error_results.at(result_type);
        const auto storage = slot(result_type);
        store(storage, result);
        const auto normal = new_block();
        const auto failed = new_block();
        auto normal_edge = edge(normal, layout.success);
        normal_edge.likelihood = MirEdge::Likelihood::Likely;
        auto error_edge = edge(failed, layout.error);
        error_edge.likelihood = MirEdge::Likelihood::Unlikely;
        block(current_).terminator = MirTerminator { MirTerminatorKind::Switch, { result },
            { normal_edge, error_edge }, span_ };
        current_ = failed;
        if (owner_.program_.debug_errors && function_.role != FunctionRole::EntryBody
            && function_.role != FunctionRole::TestBody && !source_location_.empty()) {
            MirInstruction trace;
            trace.id = next_instruction_++;
            trace.scope = scope_;
            trace.opcode = MirOpcode::ErrorTracePush;
            trace.type = owner_.tuple({ });
            trace.text = source_location_;
            trace.span = span_;
            block(current_).instructions.push_back(std::move(trace));
        }
        store(error_slot_, payload(storage, owner_.error_type_, layout.error));
        branch(route(scopes));
        current_ = normal;
        if (destination) {
            if (owner_.program_.types.records[result_type].variants.front().payload)
                payload(storage, type, layout.success, destination);
            else {
                MirInstruction unreachable_value;
                unreachable_value.opcode = MirOpcode::Constant;
                unreachable_value.type = type;
                unreachable_value.result = destination;
                emit(std::move(unreachable_value));
            }
        }
    }

    void call(MirInstruction instruction)
    {
        instruction.id = next_instruction_++;
        instruction.scope = scope_;
        instruction.span = span_;
        const auto type = instruction.type;
        const auto result = instruction.result;
        if (result)
            values_[*result] = type;
        const auto scopes = instruction.handler_scopes;
        const auto indirect = instruction.opcode == MirOpcode::IndirectCall;
        const auto internal_indirect = indirect
            && owner_.program_.types
                    .records[owner_.program_.types.resolve_alias(
                        values_.at(instruction.operands.front()))]
                    .kind
                == HIRType::Kind::Function;
        if ((!indirect && instruction.callee && owner_.wrapped_.contains(*instruction.callee))
            || internal_indirect) {
            instruction.type = owner_.result_type(type);
            instruction.result.reset();
            const auto wrapped = emit(std::move(instruction));
            unwrap(wrapped, type, scopes, result);
        } else {
            block(current_).instructions.push_back(std::move(instruction));
        }
    }

    ValueId error(const MirInstruction &instruction)
    {
        const auto &operation = owner_.operation(instruction);
        if (owner_.program_.debug_errors && !instruction.source_location.empty()) {
            MirInstruction trace;
            trace.id = next_instruction_++;
            trace.scope = instruction.scope;
            trace.opcode = MirOpcode::ErrorTracePush;
            trace.type = owner_.tuple({ });
            trace.text = instruction.source_location;
            trace.span = instruction.span;
            block(current_).instructions.push_back(std::move(trace));
        }
        auto arguments = instruction.operands;
        if (owner_.program_.test_mode) {
            MirInstruction location;
            location.opcode = MirOpcode::CallerLocation;
            location.type = owner_.location_type_;
            location.source_location = instruction.source_location;
            arguments.push_back(emit(std::move(location)));
        }
        const auto args = emit(MirOpcode::ConstructTuple, operation.payload, std::move(arguments));
        return construct(owner_.error_type_, operation.variant, { args });
    }

    BlockId route(std::vector<NodeId> scopes);
    BlockId route(const ErrorOperation &operation, std::vector<NodeId> scopes);
    void cleanup(const std::optional<NodeId> &target);
    void dispatch(const ErrorOperation &operation, const std::vector<NodeId> &scopes);
    void prepare_regions();
};

bool ErrorLowering::matches(const ErrorOperation &operation, const ErrorPattern &pattern)
{
    return operation.effect == pattern.effect_type && operation.name == pattern.operation
        && (!pattern.arguments || operation.arguments == *pattern.arguments);
}

void ErrorLowering::run()
{
    for (const auto &function : program_.functions) {
        std::map<ValueId, TypeId> values;
        for (const auto &block : function.blocks) {
            for (const auto &parameter : block.parameters)
                values.emplace(parameter.value, parameter.type);
            for (const auto &instruction : block.instructions)
                if (instruction.result)
                    values.emplace(*instruction.result, instruction.type);
        }
        for (const auto &block : function.blocks) {
            for (const auto &instruction : block.instructions) {
                if (raises(instruction)) {
                    const auto found
                        = std::ranges::find_if(operations_, [&](const auto &candidate) {
                              return candidate.effect == instruction.effect_type
                                  && candidate.name == instruction.effect_operation
                                  && candidate.arguments == instruction.generic_arguments;
                          });
                    if (found == operations_.end()) {
                        ErrorOperation operation { *instruction.effect_type,
                            *instruction.effect_operation, instruction.generic_arguments, { } };
                        for (const auto operand : instruction.operands)
                            operation.parameters.push_back(values.at(operand));
                        operations_.push_back(std::move(operation));
                    }
                }
            }
        }
    }
    if (operations_.empty()) {
        clear_lowering_state();
        return;
    }
    for (const auto &type : program_.types.records) {
        if (type.layout && type.layout->scalar_boolean)
            bool_type_ = type.id;
        if (program_.types.is_byte_slice(type.id) && type.read_only)
            location_type_ = type.id;
    }
    std::vector<HIRVariant> variants;
    for (auto &operation : operations_) {
        auto parameters = operation.parameters;
        if (program_.test_mode)
            parameters.push_back(location_type_);
        operation.payload = tuple(parameters);
        operation.variant = next_declaration_++;
        variants.push_back({ operation.variant, operation.name, operation.payload, { } });
    }
    error_type_ = enumeration("error$payload", std::move(variants));
    for (auto &function : program_.functions) {
        if (function.external_symbol)
            continue;
        for (const auto &block : function.blocks) {
            for (const auto &instruction : block.instructions) {
                if (raises(instruction) || instruction.opcode == MirOpcode::Resume
                    || instruction.opcode == MirOpcode::HandleBegin
                    || instruction.opcode == MirOpcode::Catch)
                    wrapped_.insert(function.id);
                if (instruction.opcode == MirOpcode::FunctionAddress && instruction.callee
                    && program_.types.records[program_.types.resolve_alias(instruction.type)].kind
                        == HIRType::Kind::Function)
                    wrapped_.insert(*instruction.callee);
            }
        }
        if (function.role == FunctionRole::Handler)
            wrapped_.insert(function.id);
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (const auto &function : program_.functions) {
            if (function.external_symbol || wrapped_.contains(function.id))
                continue;
            for (const auto &block : function.blocks)
                for (const auto &instruction : block.instructions)
                    if ((instruction.opcode == MirOpcode::Call && instruction.callee
                            && wrapped_.contains(*instruction.callee))
                        || instruction.opcode == MirOpcode::IndirectCall)
                        changed |= wrapped_.insert(function.id).second;
        }
    }
    for (auto &function : program_.functions) {
        if (wrapped_.contains(function.id)) {
            function.logical_return_type = function.return_type;
            function.return_type = result_type(function.return_type);
        }
        std::erase_if(function.effect_bounds, [&](auto type) { return is_error(type); });
    }
    // Indirect callable types retain their checked signature. The explicit MIR
    // result table defines the ABI mapping, including unit and never results.
    const auto type_count = program_.types.records.size();
    for (std::size_t i = 0; i < type_count; ++i) {
        const auto type = program_.types.records[i];
        if (type.kind == HIRType::Kind::Function && !type.arguments.empty())
            result_type(type.arguments.front().type_id());
    }
    for (auto &function : program_.functions)
        if (!function.external_symbol && wrapped_.contains(function.id))
            FunctionLowering(*this, function).run();
    clear_lowering_state();
}

void ErrorLowering::FunctionLowering::prepare_regions()
{
    for (const auto &block : function_.blocks) {
        for (const auto &instruction : block.instructions) {
            if (instruction.opcode != MirOpcode::HandleBegin
                && instruction.opcode != MirOpcode::Catch)
                continue;
            Region region;
            region.begin = instruction;
            region.kind = instruction.opcode == MirOpcode::Catch ? Region::Kind::Catch
                                                                 : Region::Kind::Effect;
            if (region.kind == Region::Kind::Effect)
                region.result = slot(owner_.result_type(instruction.type));
            regions_.emplace(*instruction.handler_scope, std::move(region));
        }
    }
    std::vector<BlockId> original;
    original.reserve(function_.blocks.size());
    for (const auto &block : function_.blocks)
        original.push_back(block.id);
    for (const auto id : original) {
        const auto instructions = block(id).instructions;
        for (std::size_t i = 0; i < instructions.size(); ++i) {
            const auto &instruction = instructions[i];
            if (instruction.opcode != MirOpcode::HandleEnd || !instruction.handler_scope)
                continue;
            auto &region = regions_.at(*instruction.handler_scope);
            span_ = instruction.span;
            scope_ = instruction.scope;
            current_ = id;
            const auto join = new_block();
            region.join = join;
            block(join).terminator = std::move(block(id).terminator);
            block(join).instructions.assign(
                instructions.begin() + static_cast<std::ptrdiff_t>(i + 1), instructions.end());
            block(id).instructions.resize(i);
            block(id).effect_completion_entry = false;
            if (!instruction.operands.empty()) {
                const auto value = success(instruction.type, instruction.operands.front());
                store(region.result, value);
            }
            branch(join);
            current_ = join;
            MirInstruction load = instruction;
            load.opcode = MirOpcode::Read;
            load.operands.clear();
            load.slots = { region.result };
            load.handler_scope.reset();
            load.id = next_instruction_++;
            load.type = owner_.result_type(instruction.type);
            load.result = next_value_++;
            values_[*load.result] = load.type;
            auto end = instruction;
            end.operands = { *load.result };
            block(join).instructions.insert(block(join).instructions.begin(), std::move(end));
            block(join).instructions.insert(block(join).instructions.begin(), std::move(load));
            break;
        }
    }
}

void ErrorLowering::FunctionLowering::cleanup(const std::optional<NodeId> &target)
{
    for (const auto &cleanup : std::views::reverse(function_.cleanups)) {
        if (target
            && std::ranges::find(cleanup.handler_scopes, *target) == cleanup.handler_scopes.end())
            continue;
        MirCleanupLowering::emit(
            *this, cleanup, owner_.bool_type_, span_, false,
            [&] {
                auto deferred = cleanup_actions_.at(cleanup.pending);
                deferred.result.reset();
                deferred.handler_scopes = cleanup.handler_scopes;
                deferred.operands.clear();
                for (const auto argument : cleanup.arguments)
                    deferred.operands.push_back(read(argument));
                if (owner_.raises(deferred)) {
                    store(error_slot_, error(deferred));
                    branch(route(owner_.operation(deferred), deferred.handler_scopes));
                } else if (deferred.opcode == MirOpcode::Call
                    || deferred.opcode == MirOpcode::IndirectCall) {
                    call(std::move(deferred));
                } else {
                    deferred.id = next_instruction_++;
                    block(current_).instructions.push_back(std::move(deferred));
                }
            },
            [&] {
                block(current_).terminator
                    = MirTerminator { MirTerminatorKind::Abort, { }, { }, span_ };
            });
    }
}

void ErrorLowering::FunctionLowering::dispatch(
    const ErrorOperation &operation, const std::vector<NodeId> &scopes)
{
    for (std::size_t i = scopes.size(); i-- > 0;) {
        const auto &region = regions_.at(scopes[i]);
        if (region.kind == Region::Kind::Effect) {
            cleanup(scopes[i]);
            const auto result_type = owner_.result_type(region.begin.type);
            const auto layout = owner_.program_.error_results.at(result_type);
            store(region.result, construct(result_type, layout.error, { read(error_slot_) }));
            branch(region.join);
            return;
        }
        for (const auto &clause : region.begin.catch_clauses) {
            if (!ErrorLowering::matches(operation, clause.pattern))
                continue;
            cleanup(scopes[i]);
            if (owner_.program_.debug_errors && function_.role != FunctionRole::Entry) {
                MirInstruction clear;
                clear.opcode = MirOpcode::ErrorTraceClear;
                clear.type = owner_.tuple({ });
                emit(std::move(clear));
            }
            std::vector<ValueId> parameters;
            if (!block(clause.target).parameters.empty()
                || function_.role == FunctionRole::TestEntry
                || function_.role == FunctionRole::Entry) {
                const auto arguments = slot(operation.payload);
                store(arguments, payload(error_slot_, operation.payload, operation.variant));
                if (!block(clause.target).parameters.empty())
                    for (std::size_t index = 0; index < operation.parameters.size(); ++index)
                        parameters.push_back(read(project(arguments, operation.parameters[index],
                            LocationProjection::Kind::TupleElement,
                            static_cast<DeclarationId>(index))));
                if (function_.role == FunctionRole::TestEntry) {
                    const auto print = [&](ValueId value) {
                        emit({ .opcode = MirOpcode::Print,
                            .type = owner_.tuple({ }),
                            .operands = { value },
                            .print_type = owner_.location_type_ });
                    };
                    const auto text = [&](std::string value) {
                        return emit({ .opcode = MirOpcode::Constant,
                            .type = owner_.location_type_,
                            .text = std::move(value) });
                    };
                    print(text("FAIL " + function_.test_origin->display_name + "\n  at "));
                    print(read(project(arguments, owner_.location_type_,
                        LocationProjection::Kind::TupleElement,
                        static_cast<DeclarationId>(operation.parameters.size()))));
                    print(text("\n"));
                } else if (function_.role == FunctionRole::Entry) {
                    const auto print = [&](ValueId value, TypeId type) {
                        emit({ .opcode = MirOpcode::Print,
                            .type = owner_.tuple({ }),
                            .operands = { value },
                            .print_type = type,
                            .print_stderr = true });
                    };
                    const auto text = [&](std::string value) {
                        return emit({ .opcode = MirOpcode::Constant,
                            .type = owner_.location_type_,
                            .text = std::move(value) });
                    };
                    print(text("unhandled error: " + owner_.program_.types.display(operation.effect)
                              + "." + operation.name + "\n"),
                        owner_.location_type_);
                    if (owner_.program_.debug_errors) {
                        print(text("\ncall stack:\n"), owner_.location_type_);
                        MirInstruction trace;
                        trace.opcode = MirOpcode::ErrorTracePrint;
                        trace.type = owner_.tuple({ });
                        emit(std::move(trace));
                    }
                }
            }
            branch(clause.target, std::move(parameters));
            return;
        }
    }
    cleanup(std::nullopt);
    assert(function_.logical_return_type.has_value());
    const auto result = owner_.program_.error_results.at(function_.return_type);
    const auto value = construct(function_.return_type, result.error, { read(error_slot_) });
    block(current_).terminator = MirTerminator { MirTerminatorKind::Return, { value }, { }, span_ };
}

BlockId ErrorLowering::FunctionLowering::route(std::vector<NodeId> scopes)
{
    std::erase_if(scopes, [&](auto scope) { return !regions_.contains(scope); });
    if (const auto found = routes_.find(scopes); found != routes_.end())
        return found->second;
    const auto saved = current_;
    const auto saved_span = span_;
    const auto saved_scope = scope_;
    const auto entry = new_block();
    routes_.emplace(scopes, entry);
    current_ = entry;
    if (scopes.empty()) {
        cleanup(std::nullopt);
        assert(function_.logical_return_type.has_value());
        const auto result = owner_.program_.error_results.at(function_.return_type);
        const auto value = construct(function_.return_type, result.error, { read(error_slot_) });
        block(current_).terminator
            = MirTerminator { MirTerminatorKind::Return, { value }, { }, span_ };
        current_ = saved;
        span_ = saved_span;
        scope_ = saved_scope;
        return entry;
    }
    const auto error = read(error_slot_);
    std::vector<MirEdge> cases;
    std::optional<BlockId> unhandled;
    for (const auto &operation : owner_.operations_) {
        const auto handled = std::ranges::any_of(scopes, [&](auto scope) {
            return regions_.at(scope).kind == Region::Kind::Effect
                || std::ranges::any_of(
                    regions_.at(scope).begin.catch_clauses, [&](const auto &clause) {
                        return ErrorLowering::matches(operation, clause.pattern);
                    });
        });
        if (!handled && unhandled) {
            cases.push_back(edge(*unhandled, operation.variant));
            continue;
        }
        const auto handler = new_block();
        if (!handled)
            unhandled = handler;
        cases.push_back(edge(handler, operation.variant));
        current_ = handler;
        dispatch(operation, scopes);
    }
    block(entry).terminator
        = MirTerminator { MirTerminatorKind::Switch, { error }, std::move(cases), saved_span };
    current_ = saved;
    span_ = saved_span;
    scope_ = saved_scope;
    return entry;
}

BlockId ErrorLowering::FunctionLowering::route(
    const ErrorOperation &operation, std::vector<NodeId> scopes)
{
    std::erase_if(scopes, [&](auto scope) { return !regions_.contains(scope); });
    const auto key = std::pair { scopes, operation.variant };
    if (const auto found = direct_routes_.find(key); found != direct_routes_.end())
        return found->second;
    const auto saved = current_;
    const auto saved_span = span_;
    const auto saved_scope = scope_;
    const auto entry = new_block();
    direct_routes_.emplace(key, entry);
    current_ = entry;
    dispatch(operation, scopes);
    current_ = saved;
    span_ = saved_span;
    scope_ = saved_scope;
    return entry;
}

void ErrorLowering::FunctionLowering::run()
{
    prepare_regions();
    prepare_cleanups();
    std::vector<BlockId> original;
    original.reserve(function_.blocks.size());
    for (const auto &block : function_.blocks)
        original.push_back(block.id);
    for (const auto id : original) {
        auto instructions = std::move(block(id).instructions);
        auto terminator = std::move(block(id).terminator);
        block(id).instructions.clear();
        block(id).terminator.reset();
        current_ = id;
        for (auto instruction : instructions) {
            span_ = instruction.span;
            scope_ = instruction.scope;
            source_location_ = instruction.source_location;
            if (owner_.raises(instruction)) {
                store(error_slot_, error(instruction));
                branch(route(owner_.operation(instruction), instruction.handler_scopes));
                current_ = new_block();
                // The original never-valued operation can occur in unreachable
                // expression tails. Preserve its SSA definition there.
                if (instruction.result) {
                    instruction.opcode = MirOpcode::Constant;
                    instruction.operands.clear();
                    instruction.effect_type.reset();
                    instruction.effect_operation.reset();
                    block(current_).instructions.push_back(std::move(instruction));
                }
            } else if (instruction.opcode == MirOpcode::Catch) {
                block(current_).instructions.push_back(std::move(instruction));
            } else if (instruction.opcode == MirOpcode::Call
                || instruction.opcode == MirOpcode::IndirectCall) {
                call(std::move(instruction));
            } else if (instruction.opcode == MirOpcode::Resume
                || instruction.opcode == MirOpcode::HandleEnd) {
                const auto type = instruction.type;
                const auto result = instruction.result;
                const auto scopes = instruction.handler_scopes;
                if (instruction.opcode == MirOpcode::HandleEnd) {
                    const auto completion = new_block();
                    branch(completion);
                    block(id).effect_completion_entry = false;
                    block(completion).effect_completion_entry = instruction.operands.empty();
                    current_ = completion;
                }
                instruction.type = owner_.result_type(type);
                instruction.result.reset();
                const auto wrapped = emit(std::move(instruction));
                unwrap(wrapped, type, scopes, result);
            } else {
                if (instruction.opcode == MirOpcode::HandleBegin) {
                    const auto &region = regions_.at(*instruction.handler_scope);
                    MirInstruction initial;
                    initial.opcode = MirOpcode::Constant;
                    initial.type = owner_.result_type(instruction.type);
                    initial.constant = MirUninitializedConstant { };
                    store(region.result, emit(std::move(initial)));
                    instruction.type = owner_.result_type(instruction.type);
                }
                block(current_).instructions.push_back(std::move(instruction));
            }
        }
        if (terminator && terminator->kind == MirTerminatorKind::Return
            && function_.logical_return_type) {
            const auto value = success(*function_.logical_return_type,
                terminator->operands.empty() ? std::nullopt
                                             : std::optional { terminator->operands.front() });
            terminator->operands = { value };
        }
        block(current_).terminator = std::move(terminator);
    }
    // SSA consumers are emitted after their dominators. Error successors and
    // normal successors are created together, then placed in reverse postorder.
    std::set<BlockId> visited;
    std::vector<BlockId> order;
    const auto visit = [&](BlockId id, const auto &self) -> void {
        if (!visited.insert(id).second)
            return;
        if (block(id).terminator)
            for (const auto &edge : block(id).terminator->successors)
                self(edge.target, self);
        order.push_back(id);
    };
    visit(0, visit);
    std::ranges::reverse(order);
    std::vector<MirBlock> sorted;
    sorted.reserve(function_.blocks.size());
    for (const auto id : order)
        sorted.push_back(std::move(block(id)));
    for (auto &candidate : function_.blocks)
        if (!visited.contains(candidate.id))
            sorted.push_back(std::move(candidate));
    function_.blocks = std::move(sorted);
}

} // namespace

void lower_mir_errors(MirProgram &program) { ErrorLowering(program).run(); }

} // namespace ryo::compiler
