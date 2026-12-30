#pragma once

#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Target/TargetOptions.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <ryo/compiler/driver.hpp>
#include <ryo/compiler/ir.hpp>
#include <ryo/compiler/storage_layout.hpp>

namespace ryo::compiler {

using namespace llvm;

struct LlvmBackendResult {
    std::string module;
    std::vector<DiagnosticRecord> diagnostics;

    [[nodiscard]] bool valid() const { return diagnostics.empty(); }
};

class LlvmBackend {
public:
    explicit LlvmBackend(const MirProgram &program, std::string requested_triple,
        OptLevel opt_level, bool check_unsafe = false, bool retain_module_text = false,
        unsigned codegen_units = 1, bool single_object = true);
    LlvmBackendResult lower();
    [[nodiscard]] std::optional<std::string> emit_object(const std::filesystem::path &path);
    [[nodiscard]] std::optional<std::string> emit_objects(
        const std::filesystem::path &path, std::vector<std::filesystem::path> &object_paths);

private:
    enum class ABIKind { Direct, ByVal, SRet, Coerce, Indirect, Ignore };

    enum class TargetABI {
        AArch64,
        X86_64SysV,
        X86_64Windows,
    };

    struct EnumLayout {
        StructType *storage = nullptr;
        StructType *payload_storage = nullptr;
        Type *tag_type = nullptr;
        bool typed_payload = false;
        std::vector<unsigned> variant_fields;
        unsigned tag_index = 0;
        unsigned payload_index = 0;
        unsigned payload_bytes_index = 1;
        std::uint64_t payload_alignment = 1;
        std::uint64_t payload_offset = 0;
    };

    struct ABIArg {
        ABIKind kind = ABIKind::Direct;
        TypeId type = 0;
        Type *llvm_type = nullptr;
        std::uint64_t alignment = 1;
        std::vector<Type *> pieces;
    };

    struct FunctionABI {
        std::vector<ABIArg> parameters;
        ABIArg result;
        AttributeList attributes;
        bool has_sret = false;
        bool external = false;
        bool c_variadic = false;
        bool caller_metadata = false;
        bool closure = false;
        bool effect_context = false;
    };

    std::uint64_t direct_aggregate_limit() const;

    bool is_large_copy(TypeId id);

    bool naturally_aligned_aggregate(TypeId id);

    bool target_direct_aggregate(TypeId id);

    ABIArg classify_argument(TypeId id, const MirFunction *function = nullptr,
        std::optional<SlotId> slot = std::nullopt);

    ABIArg classify_result(TypeId id);
    ABIArg classify_c_value(TypeId id, bool returning);
    Value *abi_coerce(Value *value, Type *target);

    FunctionABI function_abi(const MirFunction &function);
    FunctionABI indirect_call_abi(TypeId id);
    Function *function_value_entry(FunctionId function, TypeId type);
    Value *entry_call(
        IRBuilder<> &builder, const MirFunction &function, std::vector<Value *> arguments);
    FunctionType *abi_signature(const FunctionABI &abi);
    void declare_c_export(const MirFunction &function);

    const HIRType *semantic_type(TypeId id) const;

    std::optional<TypeId> pointer_pointee_for_alignment(TypeId id) const;
    std::uint64_t location_alignment(const MirSlot &slot);
    const std::optional<StorageLayout> &language_layout(TypeId id);

    const TypeLayoutFacts *layout_input(TypeId id) const;

    const HIRField *field_record(TypeId type, DeclarationId declaration) const;

    const HIRVariant *variant_record(TypeId type, DeclarationId declaration) const;
    [[nodiscard]] std::optional<BigInt> enum_variant_value(
        TypeId type, DeclarationId declaration) const;

    std::optional<unsigned> field_index(TypeId type, DeclarationId declaration) const;

    unsigned physical_index(TypeId type, unsigned index) const;

    StructType *aggregate_storage(TypeId id, ArrayRef<Type *> fields, StructType *named = nullptr);

    std::optional<unsigned> variant_index(TypeId type, DeclarationId declaration) const;

    const HIRType *mir_type(TypeId id) const;

    const MirFunction *mir_function(FunctionId id) const;

    bool is_aggregate_type(TypeId id) const;

    Type *slot_value_type(const MirSlot &slot);

    Type *storage_type(TypeId id);

    Type *value_type(TypeId id);

    Type *argument_type(TypeId id);

    bool is_zero_sized(TypeId id);

    static Value *undef(Type *type);

    Value *create_alloca(Type *type, std::uint64_t alignment, const Twine &name);
    void leave_continuation_owner(bool release, bool keep);

    Value *coerce(Value *value, Type *expected);

    Value *enum_address(TypeId type, Value *value);

    Value *enum_tag(TypeId type, Value *value);

    Value *equal_value(TypeId type, Value *left, Value *right);

    Type *sret_storage_type(const ABIArg &result);

    void declare_runtime();
    void annotate_runtime_attributes();

    void declare_program_entry();
    void declare_global_initializer();

    Function *declare_function(const MirFunction &function);

    void initialize_effect_dispatch();

    [[nodiscard]] static std::string dispatch_key(TypeId effect, std::string_view operation,
        const std::vector<GenericArgument> &arguments = { });

    [[nodiscard]] std::size_t dispatch_slot(TypeId effect, std::string_view operation,
        const std::vector<GenericArgument> &arguments = { }) const;

    Function *handler_wrapper(FunctionId handler);

    Value *constant(TypeId id, std::string_view text, const std::optional<BigInt> &integer_value,
        const std::optional<std::vector<std::uint64_t>> &floating_value);

    Value *value(ValueId id, TypeId fallback_type);

    Value *typed_value(ValueId id, TypeId fallback_type);

    Value *slot_pointer(SlotId id);

    std::optional<SlotId> root_slot(SlotId id) const;

    Value *slot_address(SlotId id);

    Value *slot_value(SlotId id, TypeId type);

    void create_slots(const MirFunction &function);

    void bind_parameters(const MirFunction &function);

    void save_result(const MirInstruction &instruction, Value *result);
    void propagate_length_fact(const MirInstruction &instruction);

    Value *enum_payload_address(
        TypeId type, Value *object, std::optional<DeclarationId> variant = std::nullopt);

    const EnumLayout *enum_layout(TypeId type);

    Value *enum_tag_address(TypeId type, Value *object);

    void emit_diagnostic_bytes(Value *data, Value *length);

    void emit_diagnostic_text(std::string_view text);

    void emit_diagnostic_number(Value *number, bool signed_decimal, bool hexadecimal);

    void emit_diagnostic_bytes(Value *value, bool nested);

    void emit_diagnostic_value(TypeId type, Value *value, bool nested);

    void emit_diagnostic_child(TypeId type, Value *value, bool nested);

    Function *diagnostic_function(TypeId type, bool nested);

    StructType *diagnostic_metadata_type();
    Constant *source_metadata(const std::string &source);
    const std::string &source_location(SourceSpan span) const;
    void trace_source_location(SourceSpan span);
    AllocaInst *source_trace_frame(Function *function);
    void instrument_source_traces();
    void emit_panic();
    Value *diagnostic_metadata(const MirInstruction &instruction);
    void begin_diagnostic_output();
    void finish_diagnostic_output();

    void lower_instruction(const MirInstruction &instruction);

    void add_phi_incoming(
        const MirFunction &function, const std::unordered_map<BlockId, BasicBlock *> &predecessors);

    void lower_terminator(const MirTerminator &terminator);

    BasicBlock *continuation_edge(const MirEdge &edge);

    void lower_function(const MirFunction &function);

    void lower_continuation(const MirFunction &function);

    Function *declare_continuation(const MirFunction &function);

    Value *continuation_site(const MirContinuationPoint &point);

    void propagate_suspension();
    void route_suspension();

    const MirProgram &program_;

    LLVMContext context_;

    Module module_;

    IRBuilder<> builder_;

    std::unique_ptr<TargetMachine> target_machine_;
    std::unique_ptr<DIBuilder> debug_builder_;
    std::unordered_map<std::string, DIFile *> debug_files_;

    OptLevel opt_level_ = OptLevel::O3;
    bool check_unsafe_ = false;
    bool retain_module_text_ = false;
    unsigned codegen_units_ = 1;
    bool single_object_ = true;
    std::string target_cpu_;
    std::string target_features_;
    std::vector<SmallVector<char, 0>> object_buffers_;
    std::unique_ptr<Module> optimized_module_;

    LlvmBackendResult result_;

    TargetABI target_abi_ = TargetABI::AArch64;

    std::unordered_map<TypeId, Type *> value_types_;

    std::unordered_map<TypeId, Type *> storage_types_;
    std::unordered_map<TypeId, std::optional<StorageLayout>> storage_layouts_;
    std::unordered_map<TypeId, std::vector<unsigned>> storage_field_indices_;
    std::unordered_map<DeclarationId, llvm::GlobalVariable *> globals_;

    std::unordered_map<TypeId, EnumLayout> enum_layouts_;

    std::unordered_map<FunctionId, Function *> functions_;
    std::unordered_map<FunctionId, Function *> c_exports_;

    std::unordered_map<FunctionId, FunctionABI> function_abis_;

    std::map<std::pair<FunctionId, TypeId>, Function *> function_value_entries_;

    std::unordered_map<std::uint64_t, Function *> diagnostic_functions_;

    std::unordered_map<Constant *, GlobalVariable *> byte_literals_;
    std::unordered_map<std::string, Constant *> source_metadata_;
    GlobalVariable *source_table_ = nullptr;
    GlobalVariable *source_text_ = nullptr;
    std::string source_bytes_;
    std::vector<Constant *> source_entries_;
    std::unordered_map<Function *, AllocaInst *> source_trace_frames_;
    Value *caller_metadata_ = nullptr;

    Value *diagnostic_buffer_ = nullptr;

    Value *diagnostic_position_ = nullptr;

    Value *diagnostic_failed_ = nullptr;

    std::unordered_map<ValueId, Value *> values_;

    std::unordered_map<ValueId, Value *> value_slots_;

    std::unordered_map<ValueId, TypeId> value_type_ids_;

    std::unordered_map<ValueId, std::uint64_t> known_lengths_;

    std::unordered_map<SlotId, Value *> slots_;

    std::unordered_map<BlockId, BasicBlock *> blocks_;

    Function *current_function_ = nullptr;
    SourceSpan current_source_span_ { };

    const MirFunction *current_mir_ = nullptr;

    Value *current_sret_ = nullptr;

    StructType *effect_dispatch_entry_type_ = nullptr;

    StructType *effect_dispatch_context_type_ = nullptr;

    Value *effect_context_slot_ = nullptr;

    Value *continuation_frame_ = nullptr;
    Value *continuation_owner_ = nullptr;
    Instruction *continuation_owner_anchor_ = nullptr;
    Function *continuation_owner_function_ = nullptr;
    std::uint64_t continuation_allocation_site_ = 0;

    Value *suspension_status_ = nullptr;

    bool lowering_continuation_ = false;
    Value *continuation_initial_ = nullptr;

    std::unordered_map<FunctionId, Function *> continuation_functions_;

    std::unordered_map<FunctionId, ArrayType *> continuation_frame_types_;
    std::unordered_map<FunctionId, std::vector<SlotId>> continuation_frame_slots_;
    std::unordered_map<FunctionId, std::vector<ValueId>> continuation_frame_values_;

    std::unordered_map<NodeId, const MirContinuationPoint *> current_points_;

    std::unordered_map<NodeId, std::size_t> handle_frame_indices_;

    std::unordered_map<NodeId, Value *> handle_results_;

    std::unordered_map<NodeId, Value *> handle_context_slots_;

    std::unordered_map<NodeId, BlockId> handle_end_blocks_;

    std::unordered_map<std::string, std::size_t> effect_dispatch_slots_;
    std::unordered_map<TypeId, std::vector<std::size_t>> effect_dispatch_groups_;

    std::unordered_map<FunctionId, Function *> handler_wrappers_;

    std::unordered_map<NodeId, Value *> saved_effect_contexts_;

    std::unordered_map<NodeId, Value *> active_effect_contexts_;
};

} // namespace ryo::compiler
