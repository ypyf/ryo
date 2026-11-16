#pragma once

#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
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
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <ryo/compiler/driver.hpp>
#include <ryo/compiler/ir.hpp>

namespace ryo::compiler {

using namespace llvm;

struct LlvmBackendResult {
    std::string module;
    std::vector<std::string> diagnostics;

    [[nodiscard]] bool valid() const { return diagnostics.empty(); }
};

class LlvmBackend {
public:
    explicit LlvmBackend(const MirProgram &program, std::string requested_triple,
        OptLevel opt_level);
    LlvmBackendResult lower();
    [[nodiscard]] std::optional<std::string> emit_object(const std::filesystem::path &path);

private:
    enum class ABIKind { Direct,
        ByVal,
        OwnedPointer,
        BorrowPointer,
        SRet };

    enum class TargetABI {
        AArch64,
        X86_64SysV,
        X86_64Windows,
    };

    struct EnumLayout {
        StructType *storage = nullptr;
        StructType *payload_storage = nullptr;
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
        bool verified_readonly = false;
        bool verified_noalias = false;
    };

    struct FunctionABI {
        std::vector<ABIArg> parameters;
        ABIArg result;
        bool has_sret = false;
    };

    bool is_borrow_type(TypeId id) const;

    bool is_mutable_borrow_type(TypeId id) const;

    bool is_owned_type(TypeId id) const;

    bool is_copy_type(TypeId id) const;

    std::uint64_t direct_aggregate_limit() const;

    bool is_large_copy(TypeId id);

    bool naturally_aligned_aggregate(TypeId id);

    bool target_direct_aggregate(TypeId id);

    bool verified_borrow_fact(const MirFunction *function, SlotId slot, bool mutable_) const;

    ABIArg classify_argument(TypeId id, const MirFunction *function = nullptr, std::optional<SlotId> slot = std::nullopt);

    ABIArg classify_result(TypeId id);

    FunctionABI function_abi(const MirFunction &function);

    const MirType *semantic_type(TypeId id) const;

    const MirType *type_record(TypeId id) const;

    const TypeLayoutFacts *layout_input(TypeId id) const;

    TypeId pointee_type(TypeId id) const;

    const MirField *field_record(TypeId type, DeclarationId declaration) const;

    const MirVariant *variant_record(TypeId type, DeclarationId declaration) const;

    std::optional<unsigned> field_index(TypeId type, DeclarationId declaration) const;

    std::optional<unsigned> variant_index(TypeId type, DeclarationId declaration) const;

    const MirType *mir_type(TypeId id) const;

    const MirFunction *mir_function(FunctionId id) const;

    bool is_named_handle(TypeId id) const;

    bool is_aggregate_type(TypeId id) const;

    Type *slot_value_type(const MirSlot &slot);

    Type *storage_type(TypeId id);

    Type *value_type(TypeId id);

    Type *argument_type(TypeId id);

    Value *undef(Type *type);

    AllocaInst *create_alloca(Type *type, std::uint64_t alignment, const Twine &name);

    Value *coerce(Value *value, Type *expected);

    void mark_pointer(Value *value, bool heap);

    bool pointer_is_heap(Value *value) const;

    void mark_field(Value *object, unsigned index, bool heap);

    std::optional<bool> field_is_heap(Value *object, unsigned index) const;

    Value *move_object_to_heap(TypeId type, Value *source);

    Value *ensure_owned_heap(TypeId type, Value *value);

    Value *enum_address(TypeId type, Value *value);

    Value *enum_tag(TypeId type, Value *value);

    Type *sret_storage_type(const ABIArg &result);

    void declare_runtime();

    void declare_program_entry();

    Function *declare_function(const MirFunction &function);

    Value *constant(TypeId id, std::string_view text);

    Value *value(ValueId id, TypeId fallback_type);

    Value *typed_value(ValueId id, TypeId fallback_type);

    AllocaInst *slot_pointer(SlotId id);

    std::optional<SlotId> root_slot(SlotId id) const;

    Value *slot_address(SlotId id);

    Value *slot_value(SlotId id, TypeId type);

    void create_slots(const MirFunction &function);

    void bind_parameters(const MirFunction &function);

    void save_result(const MirInstruction &instruction, Value *result);

    Value *object_value(SlotId slot);

    Value *object_address(SlotId slot);

    Value *heap_alloc(TypeId type);

    Value *zero_sized_address(std::uint64_t alignment);

    bool zero_sized_type(TypeId type);

    Value *enum_payload_address(TypeId type, Value *object);

    const EnumLayout *enum_layout(TypeId type);

    Value *enum_tag_address(TypeId type, Value *object);

    void emit_destroy_object(TypeId type, Value *object, bool release);

    void emit_cleanup_action(const MirCleanupAction &action);

    void store_result(const MirInstruction &instruction, Value *result);

    void emit_cleanup(std::optional<std::uint32_t> id);

    void emit_print_bytes(Value *data, Value *length);

    void emit_print_text(std::string_view text);

    void emit_print_number(Value *number, bool signed_decimal, bool hexadecimal);

    void emit_print_string(Value *value, bool nested);

    void emit_print_value(TypeId type, Value *value, bool nested);

    void emit_print_child(TypeId type, Value *value, bool nested);

    Function *print_function(TypeId type, bool nested);

    std::optional<TypeId> find_type_id(const TypeExpr &expression) const;

    void lower_instruction(const MirInstruction &instruction);

    void add_phi_incoming(const MirFunction &function);

    void lower_terminator(const MirTerminator &terminator);

    void lower_function(const MirFunction &function);

    void end_alloca_lifetimes();

    const MirProgram &program_;

    LLVMContext context_;

    Module module_;

    IRBuilder<> builder_;

    std::unique_ptr<TargetMachine> target_machine_;

    OptLevel opt_level_ = OptLevel::O3;

    LlvmBackendResult result_;

    TargetABI target_abi_ = TargetABI::AArch64;

    std::unordered_map<TypeId, Type *> value_types_;

    std::unordered_map<TypeId, Type *> storage_types_;

    std::unordered_map<TypeId, EnumLayout> enum_layouts_;

    std::unordered_set<TypeId> building_storage_types_;

    std::unordered_map<FunctionId, Function *> functions_;

    std::unordered_map<FunctionId, FunctionABI> function_abis_;

    std::unordered_map<std::uint64_t, Function *> print_functions_;

    Value *print_buffer_ = nullptr;

    Value *print_position_ = nullptr;

    Value *print_failed_ = nullptr;

    std::unordered_map<ValueId, Value *> values_;

    std::unordered_map<ValueId, TypeId> value_type_ids_;

    std::unordered_map<SlotId, AllocaInst *> slots_;

    // Pointer provenance is needed because a named structure value is represented
    // as a pointer while stack and Heap storage have different destruction rules.
    std::unordered_map<Value *, bool> pointer_heap_;

    std::unordered_map<Value *, bool> address_heap_;

    std::unordered_map<Value *, std::unordered_map<unsigned, bool>> object_fields_heap_;

    std::unordered_map<Value *, unsigned> known_enum_variants_;

    std::vector<AllocaInst *> lifetimed_allocas_;

    std::unordered_map<SlotId, Value *> slot_objects_;

    std::unordered_map<BlockId, BasicBlock *> blocks_;

    Function *current_function_ = nullptr;

    const MirFunction *current_mir_ = nullptr;

    Value *current_sret_ = nullptr;
};

} // namespace ryo::compiler
