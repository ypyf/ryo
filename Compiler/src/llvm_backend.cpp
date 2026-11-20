#include <ryo/compiler/llvm_backend.hpp>

#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/FileSystem.h>

namespace ryo::compiler {

using namespace llvm;

namespace {

constexpr std::uint64_t print_buffer_capacity = 4096;

}

LlvmBackend::LlvmBackend(const MirProgram &program, std::string requested_triple,
    OptLevel opt_level)
    : program_(program)
    , module_("ryo", context_)
    , builder_(context_)
    , opt_level_(opt_level)
{
    const auto triple = requested_triple.empty()
        ? sys::getDefaultTargetTriple()
        : std::move(requested_triple);
    const Triple llvm_triple(triple);
    if (!llvm_triple.isMacOSX() && !llvm_triple.isOSWindows() && !llvm_triple.isOSLinux()) {
        result_.diagnostics.push_back("unsupported target operating system in `" + triple
            + "`; supported operating systems are macOS, Windows, and Linux");
        return;
    }
    switch (llvm_triple.getArch()) {
    case Triple::aarch64:
        target_abi_ = TargetABI::AArch64;
        LLVMInitializeAArch64TargetInfo();
        LLVMInitializeAArch64Target();
        LLVMInitializeAArch64TargetMC();
        LLVMInitializeAArch64AsmPrinter();
        break;
    case Triple::x86_64:
        target_abi_ = llvm_triple.isOSWindows()
            ? TargetABI::X86_64Windows
            : TargetABI::X86_64SysV;
        LLVMInitializeX86TargetInfo();
        LLVMInitializeX86Target();
        LLVMInitializeX86TargetMC();
        LLVMInitializeX86AsmPrinter();
        break;
    default:
        result_.diagnostics.push_back("unsupported target architecture in `" + triple
            + "`; supported architectures are arm64 and x86-64");
        return;
    }
    std::string error;
    const auto *target = TargetRegistry::lookupTarget(llvm_triple, error);
    if (target == nullptr) {
        result_.diagnostics.push_back("unknown LLVM target `" + triple + "`: " + error);
        return;
    }
    const auto codegen_level = [&] {
        switch (opt_level_) {
        case OptLevel::O0:
            return CodeGenOptLevel::None;
        case OptLevel::O1:
            return CodeGenOptLevel::Less;
        case OptLevel::O2:
            return CodeGenOptLevel::Default;
        case OptLevel::O3:
            return CodeGenOptLevel::Aggressive;
        }
        return CodeGenOptLevel::Aggressive;
    }();
    target_machine_.reset(target->createTargetMachine(llvm_triple, "generic", "",
        TargetOptions { }, std::nullopt, std::nullopt, codegen_level));
    if (target_machine_ == nullptr) {
        result_.diagnostics.push_back("LLVM cannot create target machine for `" + triple + "`");
        return;
    }
    module_.setTargetTriple(llvm_triple);
    module_.setDataLayout(target_machine_->createDataLayout());
}

LlvmBackendResult LlvmBackend::lower()
{
    if (target_machine_ == nullptr)
        return result_;
    declare_runtime();
    for (const auto &function : program_.functions) {
        declare_function(function);
    }
    for (const auto &function : program_.functions) {
        lower_function(function);
    }
    declare_program_entry();

    std::string verification;
    raw_string_ostream diagnostics(verification);
    if (verifyModule(module_, &diagnostics)) {
        diagnostics.flush();
        result_.diagnostics.push_back("LLVM module verification failed: " + verification);
        return result_;
    }

    PassBuilder passes(target_machine_.get());
    LoopAnalysisManager loops;
    FunctionAnalysisManager functions;
    CGSCCAnalysisManager call_graph;
    ModuleAnalysisManager modules;
    passes.registerLoopAnalyses(loops);
    passes.registerFunctionAnalyses(functions);
    passes.registerCGSCCAnalyses(call_graph);
    passes.registerModuleAnalyses(modules);
    passes.crossRegisterProxies(loops, functions, call_graph, modules);
    const auto level = [&] {
        switch (opt_level_) {
        case OptLevel::O0:
            return OptimizationLevel::O0;
        case OptLevel::O1:
            return OptimizationLevel::O1;
        case OptLevel::O2:
            return OptimizationLevel::O2;
        case OptLevel::O3:
            return OptimizationLevel::O3;
        }
        return OptimizationLevel::O3;
    }();
    auto pipeline = level == OptimizationLevel::O0
        ? passes.buildO0DefaultPipeline(level)
        : passes.buildPerModuleDefaultPipeline(level);
    pipeline.run(module_, modules);
    verification.clear();
    if (verifyModule(module_, &diagnostics)) {
        diagnostics.flush();
        result_.diagnostics.push_back("optimized LLVM module verification failed: "
            + verification);
        return result_;
    }

    std::string text;
    raw_string_ostream output(text);
    module_.print(output, nullptr);
    output.flush();
    result_.module = std::move(text);
    return result_;
}

std::optional<std::string> LlvmBackend::emit_object(const std::filesystem::path &path)
{
    if (target_machine_ == nullptr) {
        return std::string("cannot emit an object file without a valid target");
    }
    if (result_.module.empty()) {
        return std::string("cannot emit an object file before LLVM lowering");
    }
    std::error_code error;
    raw_fd_ostream output(path.string(), error, sys::fs::OF_None);
    if (error)
        return "cannot write object file `" + path.string() + "`: " + error.message();
    legacy::PassManager passes;
    if (target_machine_->addPassesToEmitFile(passes, output, nullptr,
            CodeGenFileType::ObjectFile)) {
        return std::string("LLVM target cannot emit an object file");
    }
    passes.run(module_);
    output.flush();
    if (output.has_error())
        return "failed while writing object file `" + path.string() + "`";
    return std::nullopt;
}

bool LlvmBackend::is_borrow_type(TypeId id) const
{
    const auto *record = mir_type(id);
    return record != nullptr && (record->expression.kind == TypeExpr::Kind::Borrow || record->expression.kind == TypeExpr::Kind::MutableBorrow);
}

bool LlvmBackend::is_mutable_borrow_type(TypeId id) const
{
    const auto *record = mir_type(id);
    return record != nullptr && record->expression.kind == TypeExpr::Kind::MutableBorrow;
}

bool LlvmBackend::is_owned_type(TypeId id) const
{
    const auto *record = mir_type(id);
    if (record == nullptr)
        return false;
    if (record->expression.kind != TypeExpr::Kind::Named)
        return false;
    if (const auto *input = layout_input(id); input != nullptr
        && !input->sequence_view)
        return false;
    if (record->declaration_kind == TypeDecl::Kind::NewType
        && record->has_copy_marker && !record->underlying.has_value()) {
        return false;
    }
    if (record->underlying.has_value())
        return is_owned_type(*record->underlying);
    if (record->declaration_kind != TypeDecl::Kind::Struct
        && record->declaration_kind != TypeDecl::Kind::Enum)
        return false;
    return !is_copy_type(id);
}

bool LlvmBackend::is_copy_type(TypeId id) const
{
    const auto *record = mir_type(id);
    if (record == nullptr)
        return false;
    switch (record->expression.kind) {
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
    if (const auto *input = layout_input(id); input != nullptr) {
        if (input->scalar_bits.has_value() || input->byte_view)
            return true;
        if (input->sequence_view)
            return false;
    }
    if (record->declaration_kind == TypeDecl::Kind::NewType
        && record->has_copy_marker && !record->underlying.has_value()) {
        return true;
    }
    if (record->declaration_kind == TypeDecl::Kind::Alias) {
        return record->underlying.has_value() && is_copy_type(*record->underlying);
    }
    if (record->declaration_kind == TypeDecl::Kind::NewType) {
        return record->has_copy_marker && record->underlying.has_value()
            && is_copy_type(*record->underlying);
    }
    if (!record->has_copy_marker)
        return false;
    if (record->declaration_kind == TypeDecl::Kind::Struct) {
        return std::all_of(record->fields.begin(), record->fields.end(),
            [&](const MirField &field) { return is_copy_type(field.type); });
    }
    if (record->declaration_kind == TypeDecl::Kind::Enum) {
        return std::all_of(record->variants.begin(), record->variants.end(),
            [&](const MirVariant &variant) {
                return !variant.payload.has_value() || is_copy_type(*variant.payload);
            });
    }
    return false;
}

std::uint64_t LlvmBackend::direct_aggregate_limit() const
{
    switch (target_abi_) {
    case TargetABI::X86_64Windows:
        return 8;
    case TargetABI::AArch64:
    case TargetABI::X86_64SysV:
        return 16;
    }
    return 8;
}

bool LlvmBackend::is_large_copy(TypeId id)
{
    if (!is_copy_type(id))
        return false;
    auto *storage = storage_type(id);
    if (storage == nullptr || storage->isVoidTy() || !storage->isSized())
        return false;
    const auto size = module_.getDataLayout().getTypeAllocSize(storage);
    return size.getFixedValue() > direct_aggregate_limit();
}

bool LlvmBackend::naturally_aligned_aggregate(TypeId id)
{
    const auto *record = semantic_type(id);
    if (record == nullptr)
        return false;
    if (record->declaration_kind == TypeDecl::Kind::Struct) {
        auto *storage = dyn_cast<StructType>(storage_type(id));
        if (storage == nullptr)
            return false;
        const auto *layout = module_.getDataLayout().getStructLayout(storage);
        for (unsigned index = 0; index < record->fields.size(); ++index) {
            const auto field_type = record->fields[index].type;
            const auto field_alignment = module_.getDataLayout().getABITypeAlign(
                                                                    storage_type(field_type))
                                             .value();
            if (field_alignment > 1
                && layout->getElementOffset(index) % field_alignment != 0)
                return false;
            if (is_aggregate_type(field_type) && !naturally_aligned_aggregate(field_type)) {
                return false;
            }
        }
        return true;
    }
    if (record->declaration_kind == TypeDecl::Kind::Enum) {
        const auto *layout = enum_layout(id);
        return layout != nullptr && layout->payload_offset % layout->payload_alignment == 0;
    }
    return true;
}

bool LlvmBackend::target_direct_aggregate(TypeId id)
{
    auto *storage = storage_type(id);
    if (storage == nullptr || storage->isVoidTy() || !storage->isSized())
        return true;
    const auto size = module_.getDataLayout().getTypeAllocSize(storage).getFixedValue();
    const auto alignment = module_.getDataLayout().getABITypeAlign(storage).value();
    if (size == 0)
        return true;
    switch (target_abi_) {
    case TargetABI::X86_64Windows:
        return (size == 1 || size == 2 || size == 4 || size == 8) && alignment <= 8;
    case TargetABI::AArch64:
        return size <= 16 && alignment <= 16;
    case TargetABI::X86_64SysV:
        return size <= 16 && alignment <= 16 && naturally_aligned_aggregate(id);
    }
    return false;
}

bool LlvmBackend::verified_borrow_fact(const MirFunction *function, SlotId slot, bool mutable_) const
{
    if (function == nullptr)
        return false;
    const auto found = std::find_if(function->loans.begin(), function->loans.end(),
        [&](const MirLoanFact &fact) {
            return fact.source == slot && fact.mutable_ == mutable_;
        });
    if (found == function->loans.end())
        return false;
    return std::none_of(function->raw_pointer_facts.begin(), function->raw_pointer_facts.end(),
        [&](const MirRawPointerFact &fact) {
            return fact.target.has_value() && *fact.target == slot && !fact.proven;
        });
}

LlvmBackend::ABIArg LlvmBackend::classify_argument(TypeId id, const MirFunction *function,
    std::optional<SlotId> slot)
{
    ABIArg result;
    result.type = id;
    result.alignment = module_.getDataLayout().getABITypeAlign(
                                                  storage_type(id))
                           .value();
    if (is_borrow_type(id)) {
        result.kind = ABIKind::BorrowPointer;
        result.llvm_type = PointerType::getUnqual(context_);
        if (slot.has_value()) {
            result.verified_noalias = is_mutable_borrow_type(id)
                && verified_borrow_fact(function, *slot, true);
            result.verified_readonly = !is_mutable_borrow_type(id)
                && verified_borrow_fact(function, *slot, false);
        }
    } else if (is_owned_type(id)) {
        result.kind = ABIKind::OwnedPointer;
        result.llvm_type = PointerType::getUnqual(context_);
    } else if (is_large_copy(id) || (is_aggregate_type(id) && !target_direct_aggregate(id))) {
        result.kind = ABIKind::ByVal;
        result.llvm_type = PointerType::getUnqual(context_);
    } else {
        result.kind = ABIKind::Direct;
        result.llvm_type = argument_type(id);
    }
    return result;
}

LlvmBackend::ABIArg LlvmBackend::classify_result(TypeId id)
{
    if (auto *result_type = value_type(id); result_type->isVoidTy()) {
        return ABIArg { ABIKind::Direct, id, result_type };
    }
    ABIArg result = classify_argument(id);
    if (result.kind == ABIKind::OwnedPointer || result.kind == ABIKind::ByVal) {
        result.kind = ABIKind::SRet;
        result.llvm_type = PointerType::getUnqual(context_);
        result.alignment = is_owned_type(id)
            ? module_.getDataLayout().getABITypeAlign(
                                         PointerType::getUnqual(context_))
                  .value()
            : module_.getDataLayout().getABITypeAlign(storage_type(id)).value();
    }
    return result;
}

LlvmBackend::FunctionABI LlvmBackend::function_abi(const MirFunction &function)
{
    FunctionABI result;
    for (const auto slot : function.parameter_slots) {
        if (slot < function.slots.size())
            result.parameters.push_back(
                classify_argument(function.slots[slot].type, &function, slot));
    }
    result.result = classify_result(function.return_type);
    result.has_sret = result.result.kind == ABIKind::SRet;
    return result;
}

const MirType *LlvmBackend::semantic_type(TypeId id) const
{
    if (id >= program_.types.size())
        return nullptr;
    const auto *result = &program_.types[id];
    std::unordered_set<TypeId> visited;
    while (result->underlying.has_value() && visited.insert(result->id).second) {
        if (*result->underlying >= program_.types.size())
            break;
        result = &program_.types[*result->underlying];
    }
    return result;
}

const MirType *LlvmBackend::type_record(TypeId id) const
{
    return id < program_.types.size() ? &program_.types[id] : nullptr;
}

const TypeLayoutFacts *LlvmBackend::layout_input(TypeId id) const
{
    if (id >= program_.types.size() || !program_.types[id].layout.has_value())
        return nullptr;
    return &*program_.types[id].layout;
}

TypeId LlvmBackend::pointee_type(TypeId id) const
{
    const auto *record = type_record(id);
    if (record == nullptr || (record->expression.kind != TypeExpr::Kind::Pointer && record->expression.kind != TypeExpr::Kind::Borrow && record->expression.kind != TypeExpr::Kind::MutableBorrow))
        return id;
    const auto found = std::find_if(program_.types.begin(), program_.types.end(),
        [&](const MirType &candidate) {
            return candidate.expression.kind == TypeExpr::Kind::Named
                && candidate.expression.name == record->expression.name;
        });
    return found == program_.types.end() ? id : found->id;
}

const MirField *LlvmBackend::field_record(TypeId type, DeclarationId declaration) const
{
    const auto *record = semantic_type(type);
    if (record == nullptr)
        return nullptr;
    const auto found = std::find_if(record->fields.begin(), record->fields.end(),
        [declaration](const MirField &field) { return field.declaration == declaration; });
    return found == record->fields.end() ? nullptr : &*found;
}

const MirVariant *LlvmBackend::variant_record(TypeId type, DeclarationId declaration) const
{
    const auto *record = semantic_type(type);
    if (record == nullptr)
        return nullptr;
    const auto found = std::find_if(record->variants.begin(), record->variants.end(),
        [declaration](const MirVariant &variant) { return variant.declaration == declaration; });
    return found == record->variants.end() ? nullptr : &*found;
}

std::optional<unsigned> LlvmBackend::field_index(TypeId type, DeclarationId declaration) const
{
    const auto *record = semantic_type(type);
    if (record == nullptr)
        return std::nullopt;
    for (unsigned index = 0; index < record->fields.size(); ++index) {
        if (record->fields[index].declaration == declaration)
            return index;
    }
    return std::nullopt;
}

std::optional<unsigned> LlvmBackend::variant_index(TypeId type, DeclarationId declaration) const
{
    const auto *record = semantic_type(type);
    if (record == nullptr)
        return std::nullopt;
    for (unsigned index = 0; index < record->variants.size(); ++index) {
        if (record->variants[index].declaration == declaration)
            return index;
    }
    return std::nullopt;
}

const MirType *LlvmBackend::mir_type(TypeId id) const
{
    return id < program_.types.size() ? &program_.types[id] : nullptr;
}

const MirFunction *LlvmBackend::mir_function(FunctionId id) const
{
    const auto found = std::find_if(program_.functions.begin(), program_.functions.end(),
        [id](const MirFunction &function) { return function.id == id; });
    return found == program_.functions.end() ? nullptr : &*found;
}

bool LlvmBackend::is_named_handle(TypeId id) const
{
    return is_owned_type(id);
}

bool LlvmBackend::is_aggregate_type(TypeId id) const
{
    const auto *record = semantic_type(id);
    return record != nullptr && record->expression.kind == TypeExpr::Kind::Named
        && (record->declaration_kind == TypeDecl::Kind::Struct
            || record->declaration_kind == TypeDecl::Kind::Enum);
}

Type *LlvmBackend::slot_value_type(const MirSlot &slot)
{
    if (slot.projections.empty() && slot.storage == MirStorageKind::Heap
        && is_aggregate_type(slot.type)) {
        return PointerType::getUnqual(context_);
    }
    return argument_type(slot.type);
}

Type *LlvmBackend::storage_type(TypeId id)
{
    if (const auto found = storage_types_.find(id); found != storage_types_.end()) {
        return found->second;
    }
    const auto *record = mir_type(id);
    if (record == nullptr)
        return Type::getInt8Ty(context_);
    const auto &expression = record->expression;
    Type *result = nullptr;
    switch (expression.kind) {
    case TypeExpr::Kind::Unit:
    case TypeExpr::Kind::Never:
        result = Type::getVoidTy(context_);
        break;
    case TypeExpr::Kind::Pointer:
    case TypeExpr::Kind::Borrow:
    case TypeExpr::Kind::MutableBorrow:
        result = PointerType::getUnqual(context_);
        break;
    case TypeExpr::Kind::Named:
        if (const auto *input = layout_input(id); input != nullptr
            && input->scalar_bits.has_value()) {
            result = IntegerType::get(context_, *input->scalar_bits);
        } else if (const auto *input = layout_input(id); input != nullptr
            && input->byte_view) {
            result = StructType::get(PointerType::getUnqual(context_),
                Type::getInt64Ty(context_));
        } else if (const auto *input = layout_input(id); input != nullptr
            && input->sequence_view) {
            result = StructType::get(context_, { PointerType::getUnqual(context_), Type::getInt64Ty(context_), Type::getInt64Ty(context_) }, false);
        } else if (record->underlying.has_value()) {
            result = storage_type(*record->underlying);
        } else if (record->declaration_kind == TypeDecl::Kind::Struct) {
            auto *structure = StructType::create(context_, "ryo.storage." + std::to_string(id));
            storage_types_.emplace(id, structure);
            if (building_storage_types_.insert(id).second) {
                std::vector<Type *> fields;
                fields.reserve(record->fields.size());
                for (const auto &field : record->fields)
                    fields.push_back(value_type(field.type));
                structure->setBody(fields, false);
                building_storage_types_.erase(id);
            }
            return structure;
        } else if (record->declaration_kind == TypeDecl::Kind::Enum) {
            auto *enum_type = StructType::create(context_, "ryo.storage." + std::to_string(id));
            storage_types_.emplace(id, enum_type);
            std::uint64_t payload_size = 1;
            std::uint64_t payload_align = 1;
            Type *alignment_type = Type::getInt8Ty(context_);
            for (const auto &variant : record->variants) {
                if (variant.payload.has_value()) {
                    const auto payload_type = argument_type(*variant.payload);
                    payload_size = std::max(payload_size,
                        module_.getDataLayout().getTypeAllocSize(payload_type).getFixedValue());
                    const auto alignment = module_.getDataLayout().getABITypeAlign(
                                                                      payload_type)
                                               .value();
                    if (alignment > payload_align) {
                        payload_align = alignment;
                        alignment_type = payload_type;
                    }
                }
            }
            auto *payload_storage = StructType::get(context_, { ArrayType::get(alignment_type, 0), ArrayType::get(Type::getInt8Ty(context_), payload_size) }, false);
            enum_type->setBody({ Type::getInt32Ty(context_), payload_storage }, false);
            EnumLayout layout;
            layout.storage = enum_type;
            layout.payload_storage = payload_storage;
            layout.payload_index = 1;
            layout.payload_alignment = payload_align;
            layout.payload_offset = module_.getDataLayout().getStructLayout(enum_type)->getElementOffset(layout.payload_index);
            enum_layouts_.insert_or_assign(id, layout);
            return enum_type;
        } else {
            result = PointerType::getUnqual(context_);
        }
        break;
    }
    storage_types_.emplace(id, result);
    return result;
}

Type *LlvmBackend::value_type(TypeId id)
{
    if (const auto found = value_types_.find(id); found != value_types_.end())
        return found->second;
    const auto *record = mir_type(id);
    Type *result = nullptr;
    if (record == nullptr)
        result = Type::getInt8Ty(context_);
    else if (record->expression.kind == TypeExpr::Kind::Unit
        || record->expression.kind == TypeExpr::Kind::Never)
        result = Type::getVoidTy(context_);
    else if (record->expression.kind == TypeExpr::Kind::Named
        && record->underlying.has_value())
        result = value_type(*record->underlying);
    else if (record->expression.kind == TypeExpr::Kind::Named
        && (record->declaration_kind == TypeDecl::Kind::Struct
            || record->declaration_kind == TypeDecl::Kind::Enum)
        && !record->underlying.has_value()) {
        result = is_owned_type(id) ? PointerType::getUnqual(context_) : storage_type(id);
    } else
        result = storage_type(id);
    value_types_.emplace(id, result);
    return result;
}

Type *LlvmBackend::argument_type(TypeId id)
{
    auto *result = value_type(id);
    return result->isVoidTy() ? Type::getInt8Ty(context_) : result;
}

Value *LlvmBackend::undef(Type *type)
{
    return type == nullptr || type->isVoidTy() ? nullptr : UndefValue::get(type);
}

AllocaInst *LlvmBackend::create_alloca(Type *type, std::uint64_t alignment, const Twine &name)
{
    auto *allocation = builder_.CreateAlloca(type, nullptr, name);
    if (alignment > 1)
        allocation->setAlignment(Align(alignment));
    builder_.CreateLifetimeStart(allocation);
    lifetimed_allocas_.push_back(allocation);
    return allocation;
}

void LlvmBackend::end_alloca_lifetimes()
{
    for (auto *allocation : lifetimed_allocas_) {
        builder_.CreateLifetimeEnd(allocation);
    }
}

Value *LlvmBackend::coerce(Value *value, Type *expected)
{
    if (value == nullptr || expected == nullptr || expected->isVoidTy())
        return nullptr;
    if (value->getType() == expected)
        return value;
    if (value->getType()->isIntegerTy() && expected->isIntegerTy()) {
        return builder_.CreateIntCast(value, expected, true);
    }
    if (value->getType()->isPointerTy() && expected->isPointerTy()) {
        return builder_.CreateBitCast(value, expected);
    }
    return undef(expected);
}

void LlvmBackend::mark_pointer(Value *value, bool heap)
{
    if (value != nullptr && value->getType()->isPointerTy())
        pointer_heap_[value] = heap;
}

bool LlvmBackend::pointer_is_heap(Value *value) const
{
    if (value == nullptr)
        return false;
    const auto found = pointer_heap_.find(value);
    return found == pointer_heap_.end() ? true : found->second;
}

void LlvmBackend::mark_field(Value *object, unsigned index, bool heap)
{
    if (object != nullptr)
        object_fields_heap_[object][index] = heap;
}

std::optional<bool> LlvmBackend::field_is_heap(Value *object, unsigned index) const
{
    const auto object_found = object_fields_heap_.find(object);
    if (object_found == object_fields_heap_.end())
        return std::nullopt;
    const auto found = object_found->second.find(index);
    return found == object_found->second.end()
        ? std::nullopt
        : std::optional<bool> { found->second };
}

Value *LlvmBackend::move_object_to_heap(TypeId type, Value *source)
{
    if (source == nullptr)
        return nullptr;
    auto *destination = heap_alloc(type);
    const auto storage = storage_type(type);
    mark_pointer(destination, true);
    const auto *record = semantic_type(type);
    if (record != nullptr && record->declaration_kind == TypeDecl::Kind::Struct) {
        for (unsigned index = 0; index < record->fields.size(); ++index) {
            const auto &field = record->fields[index];
            auto *source_address = builder_.CreateStructGEP(storage, source, index,
                "move.field.source");
            auto *destination_address = builder_.CreateStructGEP(storage, destination, index,
                "move.field.destination");
            if (is_owned_type(field.type)) {
                Value *child = builder_.CreateLoad(argument_type(field.type), source_address,
                    "move.child");
                const bool child_heap = field_is_heap(source, index).value_or(address_heap_.contains(source_address) ? address_heap_.at(source_address) : pointer_is_heap(child));
                if (!child_heap)
                    child = move_object_to_heap(field.type, child);
                builder_.CreateStore(child, destination_address);
                mark_field(destination, index, true);
            } else {
                auto *value = builder_.CreateLoad(argument_type(field.type), source_address,
                    "move.field");
                builder_.CreateStore(value, destination_address);
            }
        }
    } else if (record != nullptr && record->declaration_kind == TypeDecl::Kind::Enum) {
        const auto size = module_.getDataLayout().getTypeAllocSize(storage);
        const auto align = module_.getDataLayout().getABITypeAlign(storage).value();
        builder_.CreateMemCpy(destination, MaybeAlign(align), source, MaybeAlign(align), size);
        auto *tag = builder_.CreateLoad(Type::getInt32Ty(context_),
            enum_tag_address(type, source), "move.enum.tag");
        auto *merge = BasicBlock::Create(context_, "move.enum.done", current_function_);
        auto *switch_inst = builder_.CreateSwitch(tag, merge,
            static_cast<unsigned>(record->variants.size()));
        for (unsigned index = 0; index < record->variants.size(); ++index) {
            const auto &variant = record->variants[index];
            if (!variant.payload.has_value() || !is_owned_type(*variant.payload))
                continue;
            auto *case_block = BasicBlock::Create(context_, "move.enum.case", current_function_);
            switch_inst->addCase(ConstantInt::get(Type::getInt32Ty(context_), index), case_block);
            builder_.SetInsertPoint(case_block);
            auto *source_payload = enum_payload_address(type, source);
            auto *destination_payload = enum_payload_address(type, destination);
            Value *child = builder_.CreateLoad(argument_type(*variant.payload), source_payload,
                "move.enum.child");
            const bool child_heap = field_is_heap(source, index).value_or(address_heap_.contains(source_payload) ? address_heap_.at(source_payload) : pointer_is_heap(child));
            if (!child_heap)
                child = move_object_to_heap(*variant.payload, child);
            builder_.CreateStore(child, destination_payload);
            mark_field(destination, index, true);
            builder_.CreateBr(merge);
        }
        builder_.SetInsertPoint(merge);
    } else {
        const auto size = module_.getDataLayout().getTypeAllocSize(storage);
        const auto align = module_.getDataLayout().getABITypeAlign(storage).value();
        builder_.CreateMemCpy(destination, MaybeAlign(align), source, MaybeAlign(align), size);
    }
    return destination;
}

Value *LlvmBackend::ensure_owned_heap(TypeId type, Value *value)
{
    if (value == nullptr || !is_owned_type(type) || !value->getType()->isPointerTy()) {
        return value;
    }
    return pointer_is_heap(value) ? value : move_object_to_heap(type, value);
}

Value *LlvmBackend::enum_address(TypeId type, Value *value)
{
    if (value == nullptr)
        return nullptr;
    if (value->getType()->isPointerTy())
        return value;
    auto *temporary = builder_.CreateAlloca(storage_type(type), nullptr, "enum.address");
    builder_.CreateStore(value, temporary);
    return temporary;
}

Value *LlvmBackend::enum_tag(TypeId type, Value *value)
{
    if (value == nullptr)
        return nullptr;
    if (!value->getType()->isPointerTy()) {
        return builder_.CreateExtractValue(value, { 0 }, "enum.tag.value");
    }
    return builder_.CreateLoad(Type::getInt32Ty(context_),
        enum_tag_address(type, value), "enum.tag.value");
}

Type *LlvmBackend::sret_storage_type(const LlvmBackend::ABIArg &result)
{
    return result.kind == ABIKind::SRet && is_owned_type(result.type)
        ? argument_type(result.type)
        : storage_type(result.type);
}

void LlvmBackend::declare_runtime()
{
    auto *ptr = PointerType::getUnqual(context_);
    auto alloc = module_.getOrInsertFunction("ryo_alloc",
        FunctionType::get(ptr, { Type::getInt64Ty(context_), Type::getInt64Ty(context_) }, false));
    auto *alloc_function = dyn_cast<Function>(alloc.getCallee());
    alloc_function->setReturnDoesNotAlias();
    alloc_function->addRetAttr(Attribute::NonNull);
    alloc_function->addFnAttr(Attribute::NoUnwind);
    alloc_function->addFnAttr(Attribute::NoFree);
    alloc_function->addFnAttr(Attribute::getWithAllocKind(context_,
        AllocFnKind::Alloc | AllocFnKind::Uninitialized | AllocFnKind::Aligned));
    alloc_function->addParamAttr(1, Attribute::AllocAlign);
    auto release = module_.getOrInsertFunction("ryo_release",
        FunctionType::get(Type::getVoidTy(context_), { ptr }, false));
    dyn_cast<Function>(release.getCallee())->addFnAttr(Attribute::NoUnwind);
    auto panic = module_.getOrInsertFunction("ryo_panic_abort",
        FunctionType::get(Type::getVoidTy(context_), { }, false));
    auto *panic_function = dyn_cast<Function>(panic.getCallee());
    panic_function->addFnAttr(Attribute::NoReturn);
    panic_function->addFnAttr(Attribute::NoUnwind);
    panic_function->addFnAttr(Attribute::Cold);
    auto write = module_.getOrInsertFunction("ryo_write_stdout",
        FunctionType::get(Type::getInt1Ty(context_),
            { ptr, Type::getInt64Ty(context_) }, false));
    dyn_cast<Function>(write.getCallee())->addFnAttr(Attribute::NoUnwind);
}

void LlvmBackend::declare_program_entry()
{
    const auto found = std::find_if(program_.functions.begin(), program_.functions.end(),
        [](const MirFunction &function) { return function.name == "main"; });
    if (found == program_.functions.end()) {
        result_.diagnostics.emplace_back("compilation unit has no `main` function");
        return;
    }
    auto *entry_type = FunctionType::get(Type::getInt32Ty(context_), { }, false);
    auto *entry = Function::Create(entry_type, GlobalValue::ExternalLinkage, "main", module_);
    auto *block = BasicBlock::Create(context_, "entry", entry);
    IRBuilder<> entry_builder(block);
    entry_builder.CreateCall(functions_.at(found->id), { });
    entry_builder.CreateRet(ConstantInt::get(Type::getInt32Ty(context_), 0));
}

Function *LlvmBackend::declare_function(const MirFunction &function)
{
    auto abi = function_abi(function);
    std::vector<Type *> parameters;
    if (abi.has_sret)
        parameters.push_back(PointerType::getUnqual(context_));
    for (const auto &parameter : abi.parameters) {
        parameters.push_back(parameter.llvm_type);
    }
    auto *signature = FunctionType::get(abi.has_sret ? Type::getVoidTy(context_)
                                                     : abi.result.llvm_type,
        parameters, false);
    auto *llvm_function = Function::Create(signature, GlobalValue::InternalLinkage,
        "ryo_fn_" + std::to_string(function.id), module_);
    unsigned parameter_index = 0;
    if (abi.has_sret) {
        llvm_function->addParamAttr(parameter_index++, Attribute::StructRet);
        llvm_function->addParamAttr(parameter_index - 1,
            Attribute::getWithStructRetType(context_, sret_storage_type(abi.result)));
        llvm_function->addParamAttr(parameter_index - 1,
            Attribute::getWithAlignment(context_, Align(abi.result.alignment)));
    }
    for (const auto &parameter : abi.parameters) {
        if (parameter.kind == ABIKind::ByVal) {
            llvm_function->addParamAttr(parameter_index, Attribute::ByVal);
            llvm_function->addParamAttr(parameter_index,
                Attribute::getWithByValType(context_, storage_type(parameter.type)));
            llvm_function->addParamAttr(parameter_index,
                Attribute::getWithAlignment(context_, Align(parameter.alignment)));
        } else if (parameter.kind == ABIKind::BorrowPointer) {
            if (parameter.verified_noalias) {
                llvm_function->addParamAttr(parameter_index, Attribute::NoAlias);
            } else if (parameter.verified_readonly) {
                llvm_function->addParamAttr(parameter_index, Attribute::ReadOnly);
            }
        } else if (parameter.kind == ABIKind::OwnedPointer) {
            llvm_function->addParamAttr(parameter_index,
                Attribute::getWithAlignment(context_, Align(module_.getDataLayout().getABITypeAlign(PointerType::getUnqual(context_)).value())));
        }
        ++parameter_index;
    }
    function_abis_.emplace(function.id, std::move(abi));
    functions_.emplace(function.id, llvm_function);
    return llvm_function;
}

Value *LlvmBackend::constant(TypeId id, std::string_view text)
{
    auto *type = value_type(id);
    if (type->isIntegerTy(1))
        return ConstantInt::get(type, text == "true");
    if (type->isIntegerTy()) {
        std::int64_t value = 0;
        try {
            value = std::stoll(std::string(text));
        } catch (...) {
        }
        return ConstantInt::get(type, static_cast<std::uint64_t>(value), true);
    }
    if (auto *structure = dyn_cast<StructType>(type); structure != nullptr
        && structure->getNumElements() == 2) {
        std::string literal(text);
        if (literal.size() >= 2 && literal.front() == '"' && literal.back() == '"') {
            literal = literal.substr(1, literal.size() - 2);
        }
        std::string decoded;
        decoded.reserve(literal.size());
        for (std::size_t index = 0; index < literal.size(); ++index) {
            if (literal[index] != '\\' || index + 1 >= literal.size()) {
                decoded.push_back(literal[index]);
                continue;
            }
            switch (literal[++index]) {
            case 'n':
                decoded.push_back('\n');
                break;
            case 'r':
                decoded.push_back('\r');
                break;
            case 't':
                decoded.push_back('\t');
                break;
            case '0':
                decoded.push_back('\0');
                break;
            case '"':
                decoded.push_back('"');
                break;
            case '\\':
                decoded.push_back('\\');
                break;
            default:
                break;
            }
        }
        literal = std::move(decoded);
        auto *global = builder_.CreateGlobalString(literal, "ryo.string");
        auto *zero = ConstantInt::get(Type::getInt32Ty(context_), 0);
        const std::vector<Constant *> indices { zero, zero };
        auto *ptr = ConstantExpr::getInBoundsGetElementPtr(global->getValueType(), global,
            indices);
        return ConstantStruct::get(structure, ptr,
            ConstantInt::get(Type::getInt64Ty(context_), literal.size()));
    }
    return undef(type);
}

Value *LlvmBackend::value(ValueId id, TypeId fallback_type)
{
    const auto found = values_.find(id);
    auto *expected = argument_type(fallback_type);
    return found == values_.end() ? undef(expected) : coerce(found->second, expected);
}

Value *LlvmBackend::typed_value(ValueId id, TypeId fallback_type)
{
    const auto found = value_type_ids_.find(id);
    return value(id, found == value_type_ids_.end() ? fallback_type : found->second);
}

AllocaInst *LlvmBackend::slot_pointer(SlotId id)
{
    const auto found = slots_.find(id);
    return found == slots_.end() ? nullptr : found->second;
}

std::optional<SlotId> LlvmBackend::root_slot(SlotId id) const
{
    if (current_mir_ == nullptr || id >= current_mir_->slots.size())
        return std::nullopt;
    const auto &slot = current_mir_->slots[id];
    const auto found = std::find_if(current_mir_->slots.begin(), current_mir_->slots.end(),
        [&](const MirSlot &candidate) {
            return candidate.root_kind == slot.root_kind
                && candidate.root_declaration == slot.root_declaration
                && candidate.projections.empty();
        });
    return found == current_mir_->slots.end()
        ? std::nullopt
        : std::optional<SlotId> { found->id };
}

Value *LlvmBackend::slot_address(SlotId id)
{
    if (current_mir_ == nullptr || id >= current_mir_->slots.size())
        return nullptr;
    const auto &slot = current_mir_->slots[id];
    const auto root = root_slot(id);
    if (!root.has_value())
        return nullptr;
    auto *root_alloca = slot_pointer(*root);
    if (root_alloca == nullptr)
        return nullptr;

    Value *address = nullptr;
    TypeId current_type = current_mir_->slots[*root].type;
    std::size_t projection_start = 0;
    if (!slot.projections.empty()
        && slot.projections.front().kind == LocationProjection::Kind::Dereference) {
        if (!slot.raw_pointer_value.has_value())
            return nullptr;
        address = value(*slot.raw_pointer_value, current_type);
        projection_start = 1;
        current_type = pointee_type(current_type);
    } else {
        const bool indirect = is_owned_type(current_type)
            || (root.has_value()
                && current_mir_->slots[*root].storage == MirStorageKind::Heap
                && is_aggregate_type(current_type));
        if (indirect || (current_type < program_.types.size() && (program_.types[current_type].expression.kind == TypeExpr::Kind::Borrow || program_.types[current_type].expression.kind == TypeExpr::Kind::MutableBorrow || program_.types[current_type].expression.kind == TypeExpr::Kind::Pointer))) {
            address = builder_.CreateLoad(PointerType::getUnqual(context_), root_alloca, "root.address");
            current_type = pointee_type(current_type);
        } else {
            address = root_alloca;
        }
    }
    if (address == nullptr)
        return nullptr;
    for (std::size_t index = projection_start; index < slot.projections.size(); ++index) {
        const auto &projection = slot.projections[index];
        current_type = pointee_type(current_type);
        const auto *record = semantic_type(current_type);
        if (projection.kind == LocationProjection::Kind::Field) {
            const auto field = field_index(current_type, projection.declaration);
            if (!field.has_value() || record == nullptr
                || record->declaration_kind != TypeDecl::Kind::Struct)
                return nullptr;
            address = builder_.CreateStructGEP(storage_type(current_type), address, *field,
                "field.address");
            const auto *field_info = field_record(current_type, projection.declaration);
            if (field_info == nullptr)
                return nullptr;
            current_type = field_info->type;
        } else if (projection.kind == LocationProjection::Kind::EnumPayload) {
            if (record == nullptr || record->declaration_kind != TypeDecl::Kind::Enum)
                return nullptr;
            auto *enum_storage = storage_type(current_type);
            const auto *layout = enum_layout(current_type);
            if (layout == nullptr)
                return nullptr;
            const auto payload_index = layout->payload_index;
            auto *payload_array = builder_.CreateStructGEP(enum_storage, address, payload_index,
                "enum.payload");
            payload_array = builder_.CreateStructGEP(layout->payload_storage,
                payload_array, layout->payload_bytes_index, "enum.payload.bytes");
            address = builder_.CreateInBoundsGEP(
                cast<ArrayType>(layout->payload_storage->getElementType(
                    layout->payload_bytes_index)),
                payload_array, { builder_.getInt32(0), builder_.getInt32(0) },
                "enum.payload.address");
            const auto *variant = variant_record(current_type, projection.declaration);
            if (variant == nullptr || !variant->payload.has_value())
                return nullptr;
            current_type = *variant->payload;
        } else if (projection.kind == LocationProjection::Kind::Dereference) {
            if (!slot.raw_pointer_value.has_value())
                return nullptr;
            address = value(*slot.raw_pointer_value, current_type);
            current_type = pointee_type(current_type);
        }
    }
    return address;
}

Value *LlvmBackend::slot_value(SlotId id, TypeId type)
{
    if (current_mir_ == nullptr || id >= current_mir_->slots.size())
        return undef(argument_type(type));
    const auto &slot = current_mir_->slots[id];
    Value *address = nullptr;
    if (slot.projections.empty()) {
        address = slot_pointer(id);
    } else {
        address = slot_address(id);
    }
    if (address == nullptr)
        return undef(argument_type(type));
    return builder_.CreateLoad(slot_value_type(slot), address, "slot.value");
}

void LlvmBackend::create_slots(const MirFunction &function)
{
    for (const auto &slot : function.slots) {
        builder_.SetInsertPoint(&current_function_->getEntryBlock(),
            current_function_->getEntryBlock().begin());
        auto *slot_type = slot_value_type(slot);
        const auto alignment = slot_type->isVoidTy() ? 1
                                                     : module_.getDataLayout().getABITypeAlign(slot_type).value();
        slots_[slot.id] = create_alloca(slot_type, alignment,
            "slot_" + std::to_string(slot.id));
    }
}

void LlvmBackend::bind_parameters(const MirFunction &function)
{
    const auto abi = function_abis_.at(function.id);
    auto argument = current_function_->arg_begin();
    if (abi.has_sret) {
        current_sret_ = &*argument++;
    } else {
        current_sret_ = nullptr;
    }
    std::size_t parameter_index = 0;
    for (const auto slot_id : function.parameter_slots) {
        if (argument == current_function_->arg_end() || slot_id >= function.slots.size())
            break;
        auto *destination = slot_pointer(slot_id);
        if (destination != nullptr) {
            const auto &parameter = abi.parameters[parameter_index];
            if (parameter.kind == ABIKind::ByVal) {
                auto *loaded = builder_.CreateLoad(storage_type(parameter.type), &*argument,
                    "byval.parameter");
                builder_.CreateStore(coerce(loaded, argument_type(function.slots[slot_id].type)),
                    destination);
            } else {
                builder_.CreateStore(coerce(&*argument,
                                         argument_type(function.slots[slot_id].type)),
                    destination);
            }
        }
        ++argument;
        ++parameter_index;
    }
}

void LlvmBackend::save_result(const MirInstruction &instruction, Value *result)
{
    if (!instruction.result.has_value() || result == nullptr)
        return;
    values_[*instruction.result] = result;
    value_type_ids_[*instruction.result] = instruction.type;
}

Value *LlvmBackend::object_value(SlotId slot)
{
    if (current_mir_ == nullptr || slot >= current_mir_->slots.size())
        return nullptr;
    auto *object = slot_value(slot, current_mir_->slots[slot].type);
    if (object != nullptr && object->getType()->isPointerTy()) {
        mark_pointer(object, current_mir_->slots[slot].storage == MirStorageKind::Heap);
        const auto source = slot_objects_.find(slot);
        if (source != slot_objects_.end()) {
            const auto fields = object_fields_heap_.find(source->second);
            if (fields != object_fields_heap_.end())
                object_fields_heap_[object] = fields->second;
            if (const auto known = known_enum_variants_.find(source->second);
                known != known_enum_variants_.end())
                known_enum_variants_[object] = known->second;
        }
    }
    return object;
}

Value *LlvmBackend::object_address(SlotId slot)
{
    if (current_mir_ == nullptr || slot >= current_mir_->slots.size())
        return nullptr;
    const auto &mir_slot = current_mir_->slots[slot];
    if (mir_slot.projections.empty() && is_named_handle(mir_slot.type)) {
        return object_value(slot);
    }
    return slot_address(slot);
}

Value *LlvmBackend::heap_alloc(TypeId type)
{
    auto *storage = storage_type(type);
    const auto size = module_.getDataLayout().getTypeAllocSize(storage);
    const auto align = module_.getDataLayout().getABITypeAlign(storage).value();
    if (size == 0)
        return zero_sized_address(align);
    return builder_.CreateCall(module_.getFunction("ryo_alloc"), { ConstantInt::get(Type::getInt64Ty(context_), size), ConstantInt::get(Type::getInt64Ty(context_), align) }, "heap.object");
}

Value *LlvmBackend::zero_sized_address(std::uint64_t alignment)
{
    if (alignment == 0)
        alignment = 1;
    const auto pointer_bits = module_.getDataLayout().getPointerSizeInBits();
    auto *integer_type = IntegerType::get(context_, pointer_bits);
    auto *address = ConstantInt::get(integer_type, alignment);
    return ConstantExpr::getIntToPtr(address, PointerType::getUnqual(context_));
}

bool LlvmBackend::zero_sized_type(TypeId type)
{
    auto *storage = storage_type(type);
    return storage != nullptr && storage->isSized()
        && module_.getDataLayout().getTypeAllocSize(storage).isZero();
}

Value *LlvmBackend::enum_payload_address(TypeId type, Value *object)
{
    auto *enum_storage = storage_type(type);
    const auto *layout = enum_layout(type);
    if (layout == nullptr)
        return nullptr;
    auto *payload_array = builder_.CreateStructGEP(enum_storage, object, layout->payload_index,
        "enum.payload");
    payload_array = builder_.CreateStructGEP(layout->payload_storage,
        payload_array, layout->payload_bytes_index, "enum.payload.bytes");
    return builder_.CreateInBoundsGEP(
        cast<ArrayType>(layout->payload_storage->getElementType(layout->payload_bytes_index)),
        payload_array, { builder_.getInt32(0), builder_.getInt32(0) },
        "enum.payload.address");
}

const LlvmBackend::EnumLayout *LlvmBackend::enum_layout(TypeId type)
{
    (void)storage_type(type);
    const auto found = enum_layouts_.find(type);
    return found == enum_layouts_.end() ? nullptr : &found->second;
}

Value *LlvmBackend::enum_tag_address(TypeId type, Value *object)
{
    const auto *layout = enum_layout(type);
    return layout == nullptr ? nullptr
                             : builder_.CreateStructGEP(layout->storage, object, layout->tag_index,
                                   "enum.tag");
}

void LlvmBackend::emit_destroy_object(TypeId type, Value *object, bool release)
{
    if (object == nullptr)
        return;
    if (is_copy_type(type)) {
        return;
    }
    const auto *record = semantic_type(type);
    if (record == nullptr)
        return;
    if (record->drop_function.has_value()) {
        const auto found = functions_.find(*record->drop_function);
        if (found != functions_.end())
            builder_.CreateCall(found->second, { object });
    }
    if (record->declaration_kind == TypeDecl::Kind::Struct) {
        std::size_t reverse_index = 0;
        for (auto field = record->fields.rbegin(); field != record->fields.rend(); ++field, ++reverse_index) {
            if (!is_named_handle(field->type))
                continue;
            auto *field_address = builder_.CreateStructGEP(storage_type(type), object,
                static_cast<unsigned>(record->fields.size() - 1 - reverse_index), "drop.field");
            auto *child = builder_.CreateLoad(argument_type(field->type), field_address,
                "drop.object");
            const auto field_index = static_cast<unsigned>(record->fields.size() - 1 - reverse_index);
            const auto field_heap = field_is_heap(object, field_index).value_or(address_heap_.contains(field_address) ? address_heap_.at(field_address) : pointer_is_heap(child));
            emit_destroy_object(field->type, child, field_heap);
        }
    } else if (record->declaration_kind == TypeDecl::Kind::Enum) {
        auto *tag_address = enum_tag_address(type, object);
        auto *tag = builder_.CreateLoad(Type::getInt32Ty(context_), tag_address, "enum.tag.value");
        auto *merge = BasicBlock::Create(context_, "drop.enum.done", current_function_);
        auto *switch_inst = builder_.CreateSwitch(tag, merge,
            static_cast<unsigned>(record->variants.size()));
        for (unsigned index = 0; index < record->variants.size(); ++index) {
            const auto &variant = record->variants[index];
            if (!variant.payload.has_value() || !is_named_handle(*variant.payload))
                continue;
            auto *case_block = BasicBlock::Create(context_, "drop.enum.case", current_function_);
            switch_inst->addCase(ConstantInt::get(Type::getInt32Ty(context_), index), case_block);
            builder_.SetInsertPoint(case_block);
            auto *payload_address = enum_payload_address(type, object);
            auto *payload = builder_.CreateLoad(argument_type(*variant.payload), payload_address,
                "drop.enum.payload");
            const auto payload_heap = field_is_heap(object, index).value_or(address_heap_.contains(payload_address) ? address_heap_.at(payload_address) : pointer_is_heap(payload));
            emit_destroy_object(*variant.payload, payload, payload_heap);
            builder_.CreateBr(merge);
        }
        builder_.SetInsertPoint(merge);
    }
    if (release && !zero_sized_type(type))
        builder_.CreateCall(module_.getFunction("ryo_release"), { object });
}

void LlvmBackend::emit_cleanup_action(const MirCleanupAction &action)
{
    if (current_mir_ == nullptr || action.slot >= current_mir_->slots.size())
        return;
    const auto &slot = current_mir_->slots[action.slot];
    if (is_copy_type(slot.type)
        && action.kind != MirCleanupAction::Kind::ReleaseStorage)
        return;
    switch (action.kind) {
    case MirCleanupAction::Kind::InvokeUserDrop:
        if (action.callee.has_value()) {
            const auto found = functions_.find(*action.callee);
            if (found != functions_.end()) {
                if (auto *object = object_value(action.slot))
                    builder_.CreateCall(found->second, { object });
            }
        }
        break;
    case MirCleanupAction::Kind::DestroyOwnedFields:
        if (auto *object = object_value(action.slot)) {
            const auto *record = semantic_type(slot.type);
            if (record != nullptr && record->declaration_kind == TypeDecl::Kind::Struct) {
                for (auto field = record->fields.rbegin(); field != record->fields.rend(); ++field) {
                    if (!is_named_handle(field->type))
                        continue;
                    const auto index = static_cast<unsigned>(field - record->fields.rbegin());
                    auto *field_address = builder_.CreateStructGEP(storage_type(slot.type), object,
                        static_cast<unsigned>(record->fields.size() - 1 - index), "drop.field");
                    auto *child = builder_.CreateLoad(argument_type(field->type), field_address);
                    const auto field_index = static_cast<unsigned>(record->fields.size() - 1 - index);
                    const auto field_heap = field_is_heap(object, field_index).value_or(address_heap_.contains(field_address) ? address_heap_.at(field_address) : pointer_is_heap(child));
                    emit_destroy_object(field->type, child, field_heap);
                }
            }
        }
        break;
    case MirCleanupAction::Kind::ReleaseStorage:
        if (slot.storage == MirStorageKind::Heap && is_owned_type(slot.type)
            && !zero_sized_type(slot.type)) {
            if (auto *object = object_value(action.slot)) {
                builder_.CreateCall(module_.getFunction("ryo_release"), { object });
            }
        }
        break;
    case MirCleanupAction::Kind::EndTemporary:
        break;
    }
}

void LlvmBackend::store_result(const MirInstruction &instruction, Value *result)
{
    if (!instruction.destination.has_value() || result == nullptr
        || current_mir_ == nullptr || *instruction.destination >= current_mir_->slots.size())
        return;
    const auto &destination = current_mir_->slots[*instruction.destination];
    auto *address = destination.projections.empty()
        ? static_cast<Value *>(slot_pointer(*instruction.destination))
        : slot_address(*instruction.destination);
    if (address == nullptr)
        return;
    auto *stored = coerce(result, slot_value_type(destination));
    builder_.CreateStore(stored, address);
    if (stored != nullptr && stored->getType()->isPointerTy()) {
        address_heap_[address] = pointer_is_heap(stored);
        if (destination.projections.empty())
            slot_objects_[*instruction.destination] = stored;
    }
}

void LlvmBackend::emit_cleanup(std::optional<std::uint32_t> id)
{
    if (!id.has_value() || current_mir_ == nullptr)
        return;
    const auto found = std::find_if(current_mir_->cleanup_blocks.begin(),
        current_mir_->cleanup_blocks.end(),
        [&](const MirCleanupBlock &cleanup) { return cleanup.id == *id; });
    if (found == current_mir_->cleanup_blocks.end())
        return;
    for (const auto &action : found->actions)
        emit_cleanup_action(action);
}

std::optional<TypeId> LlvmBackend::find_type_id(const TypeExpr &expression) const
{
    const auto same = [&](const TypeExpr &left, const TypeExpr &right, const auto &self) -> bool {
        if (left.kind != right.kind || left.name != right.name
            || left.arguments.size() != right.arguments.size())
            return false;
        for (std::size_t index = 0; index < left.arguments.size(); ++index) {
            if (!self(left.arguments[index], right.arguments[index], self))
                return false;
        }
        return true;
    };
    for (const auto &type : program_.types) {
        if (same(type.expression, expression, same))
            return type.id;
    }
    return std::nullopt;
}

void LlvmBackend::emit_print_bytes(Value *data, Value *length)
{
    auto *start = builder_.GetInsertBlock();
    auto *copy = BasicBlock::Create(context_, "print.copy", current_function_);
    auto *flush = BasicBlock::Create(context_, "print.flush", current_function_);
    auto *advance = BasicBlock::Create(context_, "print.advance", current_function_);
    auto *done = BasicBlock::Create(context_, "print.copy.done", current_function_);
    auto *failed = builder_.CreateLoad(builder_.getInt1Ty(), print_failed_);
    builder_.CreateCondBr(builder_.CreateAnd(
                              builder_.CreateICmpNE(length, builder_.getInt64(0)),
                              builder_.CreateNot(failed)),
        copy, done);

    builder_.SetInsertPoint(copy);
    auto *remaining = builder_.CreatePHI(builder_.getInt64Ty(), 2);
    auto *offset = builder_.CreatePHI(builder_.getInt64Ty(), 2);
    remaining->addIncoming(length, start);
    offset->addIncoming(builder_.getInt64(0), start);
    auto *position = builder_.CreateLoad(builder_.getInt64Ty(), print_position_);
    auto *available = builder_.CreateSub(builder_.getInt64(print_buffer_capacity), position);
    auto *count = builder_.CreateSelect(builder_.CreateICmpULT(remaining, available),
        remaining, available);
    auto *destination = builder_.CreateInBoundsGEP(builder_.getInt8Ty(), print_buffer_, position);
    auto *source = builder_.CreateInBoundsGEP(builder_.getInt8Ty(), data, offset);
    builder_.CreateMemCpy(destination, MaybeAlign(1), source, MaybeAlign(1), count);
    auto *next_position = builder_.CreateAdd(position, count);
    auto *next_remaining = builder_.CreateSub(remaining, count);
    auto *next_offset = builder_.CreateAdd(offset, count);
    builder_.CreateStore(next_position, print_position_);
    builder_.CreateCondBr(
        builder_.CreateICmpEQ(next_position, builder_.getInt64(print_buffer_capacity)),
        flush, advance);

    builder_.SetInsertPoint(flush);
    auto *written = builder_.CreateCall(module_.getFunction("ryo_write_stdout"),
        { print_buffer_, builder_.getInt64(print_buffer_capacity) });
    builder_.CreateStore(builder_.CreateNot(written), print_failed_);
    builder_.CreateStore(builder_.getInt64(0), print_position_);
    builder_.CreateBr(advance);

    builder_.SetInsertPoint(advance);
    auto *can_continue = builder_.CreateAnd(
        builder_.CreateICmpNE(next_remaining, builder_.getInt64(0)),
        builder_.CreateNot(builder_.CreateLoad(builder_.getInt1Ty(), print_failed_)));
    builder_.CreateCondBr(can_continue, copy, done);
    remaining->addIncoming(next_remaining, advance);
    offset->addIncoming(next_offset, advance);
    builder_.SetInsertPoint(done);
}

void LlvmBackend::emit_print_text(std::string_view text)
{
    if (text.empty())
        return;
    auto *global = builder_.CreateGlobalString(StringRef(text.data(), text.size()), "print.text");
    auto *bytes = builder_.CreateInBoundsGEP(global->getValueType(), global,
        { builder_.getInt32(0), builder_.getInt32(0) });
    emit_print_bytes(bytes, builder_.getInt64(text.size()));
}

void LlvmBackend::emit_print_number(Value *number, bool signed_decimal,
    bool hexadecimal)
{
    auto *integer = number->getType()->isPointerTy()
        ? builder_.CreatePtrToInt(number, builder_.getInt64Ty())
        : builder_.CreateIntCast(number, builder_.getInt64Ty(), signed_decimal);
    auto *negative = signed_decimal
        ? builder_.CreateICmpSLT(integer, builder_.getInt64(0))
        : static_cast<Value *>(builder_.getFalse());
    auto *magnitude = signed_decimal
        ? builder_.CreateSelect(negative, builder_.CreateSub(builder_.getInt64(0), integer), integer)
        : integer;
    auto *array_type = ArrayType::get(builder_.getInt8Ty(), 32);
    IRBuilder<> entry_builder(&current_function_->getEntryBlock(),
        current_function_->getEntryBlock().begin());
    auto *buffer = entry_builder.CreateAlloca(array_type, nullptr, "print.digits");
    auto *position = entry_builder.CreateAlloca(builder_.getInt64Ty());
    auto *remaining = entry_builder.CreateAlloca(builder_.getInt64Ty());
    builder_.CreateStore(builder_.getInt64(32), position);
    builder_.CreateStore(magnitude, remaining);
    auto *loop = BasicBlock::Create(context_, "print.digit", current_function_);
    auto *finished = BasicBlock::Create(context_, "print.digits.done", current_function_);
    builder_.CreateBr(loop);
    builder_.SetInsertPoint(loop);
    auto *value = builder_.CreateLoad(builder_.getInt64Ty(), remaining);
    auto *radix = builder_.getInt64(hexadecimal ? 16 : 10);
    auto *digit = builder_.CreateURem(value, radix);
    auto *quotient = builder_.CreateUDiv(value, radix);
    auto *ascii = hexadecimal
        ? builder_.CreateSelect(builder_.CreateICmpULT(digit, builder_.getInt64(10)),
              builder_.CreateAdd(digit, builder_.getInt64('0')),
              builder_.CreateAdd(digit, builder_.getInt64('a' - 10)))
        : builder_.CreateAdd(digit, builder_.getInt64('0'));
    auto *next = builder_.CreateSub(builder_.CreateLoad(builder_.getInt64Ty(), position),
        builder_.getInt64(1));
    builder_.CreateStore(next, position);
    auto *address = builder_.CreateInBoundsGEP(array_type, buffer,
        { builder_.getInt64(0), next });
    builder_.CreateStore(builder_.CreateTrunc(ascii, builder_.getInt8Ty()), address);
    builder_.CreateStore(quotient, remaining);
    builder_.CreateCondBr(builder_.CreateICmpNE(quotient, builder_.getInt64(0)), loop, finished);
    builder_.SetInsertPoint(finished);
    if (signed_decimal) {
        auto *minus = BasicBlock::Create(context_, "print.minus", current_function_);
        auto *ready = BasicBlock::Create(context_, "print.number.ready", current_function_);
        builder_.CreateCondBr(negative, minus, ready);
        builder_.SetInsertPoint(minus);
        auto *offset = builder_.CreateSub(builder_.CreateLoad(builder_.getInt64Ty(), position),
            builder_.getInt64(1));
        builder_.CreateStore(offset, position);
        builder_.CreateStore(builder_.getInt8('-'), builder_.CreateInBoundsGEP(array_type, buffer, { builder_.getInt64(0), offset }));
        builder_.CreateBr(ready);
        builder_.SetInsertPoint(ready);
    }
    auto *begin = builder_.CreateLoad(builder_.getInt64Ty(), position);
    emit_print_bytes(builder_.CreateInBoundsGEP(array_type, buffer,
                         { builder_.getInt64(0), begin }),
        builder_.CreateSub(builder_.getInt64(32), begin));
}

void LlvmBackend::emit_print_string(Value *value, bool nested)
{
    auto *bytes = builder_.CreateExtractValue(value, { 0 });
    auto *length = builder_.CreateExtractValue(value, { 1 });
    if (!nested) {
        emit_print_bytes(bytes, length);
        return;
    }
    emit_print_text("\"");
    auto *index = builder_.CreateAlloca(builder_.getInt64Ty());
    builder_.CreateStore(builder_.getInt64(0), index);
    auto *loop = BasicBlock::Create(context_, "print.string", current_function_);
    auto *body = BasicBlock::Create(context_, "print.string.byte", current_function_);
    auto *advance = BasicBlock::Create(context_, "print.string.advance", current_function_);
    auto *done = BasicBlock::Create(context_, "print.string.done", current_function_);
    builder_.CreateBr(loop);
    builder_.SetInsertPoint(loop);
    auto *offset = builder_.CreateLoad(builder_.getInt64Ty(), index);
    builder_.CreateCondBr(builder_.CreateICmpULT(offset, length), body, done);
    builder_.SetInsertPoint(body);
    auto *address = builder_.CreateInBoundsGEP(builder_.getInt8Ty(), bytes, offset);
    auto *byte = builder_.CreateLoad(builder_.getInt8Ty(), address);
    auto *ordinary = BasicBlock::Create(context_, "print.string.raw", current_function_);
    auto *control = BasicBlock::Create(context_, "print.string.control", current_function_);
    auto *raw = BasicBlock::Create(context_, "print.string.raw.byte", current_function_);
    auto *dispatch = builder_.CreateSwitch(byte, ordinary, 6);
    const std::pair<unsigned, std::string_view> escapes[] = {
        { '"', "\\\"" }, { '\\', "\\\\" }, { '\n', "\\n" },
        { '\r', "\\r" }, { '\t', "\\t" }, { 0, "\\0" }
    };
    for (const auto &[character, escaped] : escapes) {
        auto *case_block = BasicBlock::Create(context_, "print.string.escape", current_function_);
        dispatch->addCase(builder_.getInt8(character), case_block);
        builder_.SetInsertPoint(case_block);
        emit_print_text(escaped);
        builder_.CreateBr(advance);
    }
    builder_.SetInsertPoint(ordinary);
    auto *is_control = builder_.CreateOr(
        builder_.CreateICmpULT(byte, builder_.getInt8(32)),
        builder_.CreateICmpEQ(byte, builder_.getInt8(127)));
    auto *check_c1 = BasicBlock::Create(context_, "print.string.c1.check", current_function_);
    builder_.CreateCondBr(is_control, control, check_c1);
    builder_.SetInsertPoint(check_c1);
    auto *next_offset = builder_.CreateAdd(offset, builder_.getInt64(1));
    auto *has_c1 = builder_.CreateAnd(builder_.CreateICmpEQ(byte, builder_.getInt8(0xc2)),
        builder_.CreateICmpULT(next_offset, length));
    auto *read_c1 = BasicBlock::Create(context_, "print.string.c1.read", current_function_);
    builder_.CreateCondBr(has_c1, read_c1, raw);
    builder_.SetInsertPoint(read_c1);
    auto *next_byte = builder_.CreateLoad(builder_.getInt8Ty(),
        builder_.CreateInBoundsGEP(builder_.getInt8Ty(), bytes, next_offset));
    auto *is_c1 = builder_.CreateAnd(
        builder_.CreateICmpUGE(next_byte, builder_.getInt8(0x80)),
        builder_.CreateICmpULE(next_byte, builder_.getInt8(0x9f)));
    auto *escape_c1 = BasicBlock::Create(context_, "print.string.c1.escape", current_function_);
    builder_.CreateCondBr(is_c1, escape_c1, raw);
    builder_.SetInsertPoint(escape_c1);
    emit_print_text("\\u{");
    emit_print_number(builder_.CreateZExt(next_byte, builder_.getInt64Ty()),
        false, true);
    emit_print_text("}");
    builder_.CreateStore(next_offset, index);
    builder_.CreateBr(advance);
    builder_.SetInsertPoint(raw);
    emit_print_bytes(address, builder_.getInt64(1));
    builder_.CreateBr(advance);
    builder_.SetInsertPoint(control);
    emit_print_text("\\u{");
    emit_print_number(builder_.CreateZExt(byte, builder_.getInt64Ty()), false, true);
    emit_print_text("}");
    builder_.CreateBr(advance);
    builder_.SetInsertPoint(advance);
    builder_.CreateStore(builder_.CreateAdd(builder_.CreateLoad(builder_.getInt64Ty(), index),
                             builder_.getInt64(1)),
        index);
    builder_.CreateBr(loop);
    builder_.SetInsertPoint(done);
    emit_print_text("\"");
}

void LlvmBackend::emit_print_child(TypeId type, Value *value, bool nested)
{
    builder_.CreateCall(print_function(type, nested),
        { coerce(value, argument_type(type)), print_buffer_, print_position_, print_failed_ });
}

Function *LlvmBackend::print_function(TypeId type, bool nested)
{
    const auto key = (static_cast<std::uint64_t>(type) << 1) | nested;
    if (const auto found = print_functions_.find(key); found != print_functions_.end())
        return found->second;
    auto *signature = FunctionType::get(builder_.getVoidTy(),
        { argument_type(type), PointerType::getUnqual(context_),
            PointerType::getUnqual(context_), PointerType::getUnqual(context_) }, false);
    auto *function = Function::Create(signature, GlobalValue::InternalLinkage,
        "ryo_print_" + std::to_string(type) + (nested ? "_nested" : ""), module_);
    print_functions_.emplace(key, function);
    IRBuilder<>::InsertPointGuard guard(builder_);
    auto *previous = current_function_;
    auto *previous_buffer = print_buffer_;
    auto *previous_position = print_position_;
    auto *previous_failed = print_failed_;
    current_function_ = function;
    builder_.SetInsertPoint(BasicBlock::Create(context_, "entry", function));
    auto argument = function->arg_begin();
    auto *data = &*argument++;
    print_buffer_ = &*argument++;
    print_position_ = &*argument++;
    print_failed_ = &*argument++;
    emit_print_value(type, data, nested);
    builder_.CreateRetVoid();
    current_function_ = previous;
    print_buffer_ = previous_buffer;
    print_position_ = previous_position;
    print_failed_ = previous_failed;
    return function;
}

void LlvmBackend::emit_print_value(TypeId type, Value *value, bool nested)
{
    const auto *record = type_record(type);
    if (record == nullptr)
        return;
    const auto &expression = record->expression;
    if (expression.kind == TypeExpr::Kind::Unit) {
        emit_print_text("()");
        return;
    }
    if (expression.kind == TypeExpr::Kind::Pointer) {
        emit_print_text("0x");
        emit_print_number(value, false, true);
        return;
    }
    if (expression.kind == TypeExpr::Kind::Borrow
        || expression.kind == TypeExpr::Kind::MutableBorrow) {
        TypeExpr pointee { TypeExpr::Kind::Named, expression.name, expression.arguments, { } };
        const auto target = find_type_id(pointee);
        if (!target.has_value()) {
            result_.diagnostics.push_back("cannot resolve print Borrow target type");
            return;
        }
        auto *target_value = is_owned_type(*target) ? value
                                                    : builder_.CreateLoad(argument_type(*target), value);
        emit_print_child(*target, target_value, nested);
        return;
    }
    if (expression.kind != TypeExpr::Kind::Named)
        return;
    if (const auto *input = layout_input(type); input != nullptr
        && input->scalar_bits.has_value() && !input->scalar_boolean) {
        emit_print_number(value, input->scalar_signed.value_or(false), false);
        return;
    }
    if (const auto *input = layout_input(type); input != nullptr && input->scalar_boolean) {
        auto *yes = BasicBlock::Create(context_, "print.true", current_function_);
        auto *no = BasicBlock::Create(context_, "print.false", current_function_);
        auto *done = BasicBlock::Create(context_, "print.bool.done", current_function_);
        builder_.CreateCondBr(value, yes, no);
        builder_.SetInsertPoint(yes);
        emit_print_text("true");
        builder_.CreateBr(done);
        builder_.SetInsertPoint(no);
        emit_print_text("false");
        builder_.CreateBr(done);
        builder_.SetInsertPoint(done);
        return;
    }
    if (const auto *input = layout_input(type); input != nullptr && input->byte_view) {
        emit_print_string(value, nested);
        return;
    }
    if (const auto *input = layout_input(type); input != nullptr
        && input->sequence_view && expression.arguments.size() == 1) {
        const auto element = find_type_id(expression.arguments.front());
        if (!element.has_value()) {
            result_.diagnostics.push_back("cannot resolve Vec element type for print");
            return;
        }
        auto *vector = value->getType()->isPointerTy()
            ? builder_.CreateLoad(storage_type(type), value)
            : value;
        auto *data = builder_.CreateExtractValue(vector, { 0 });
        auto *length = builder_.CreateExtractValue(vector, { 1 });
        emit_print_text("[");
        auto *index = builder_.CreateAlloca(builder_.getInt64Ty());
        builder_.CreateStore(builder_.getInt64(0), index);
        auto *loop = BasicBlock::Create(context_, "print.vec.loop", current_function_);
        auto *body = BasicBlock::Create(context_, "print.vec.element", current_function_);
        auto *done = BasicBlock::Create(context_, "print.vec.done", current_function_);
        builder_.CreateBr(loop);
        builder_.SetInsertPoint(loop);
        auto *position = builder_.CreateLoad(builder_.getInt64Ty(), index);
        builder_.CreateCondBr(builder_.CreateICmpULT(position, length), body, done);
        builder_.SetInsertPoint(body);
        auto *comma = BasicBlock::Create(context_, "print.vec.comma", current_function_);
        auto *element_block = BasicBlock::Create(context_, "print.vec.value", current_function_);
        builder_.CreateCondBr(builder_.CreateICmpNE(position, builder_.getInt64(0)),
            comma, element_block);
        builder_.SetInsertPoint(comma);
        emit_print_text(", ");
        builder_.CreateBr(element_block);
        builder_.SetInsertPoint(element_block);
        auto *address = builder_.CreateInBoundsGEP(argument_type(*element), data, position);
        emit_print_child(*element, builder_.CreateLoad(argument_type(*element), address), true);
        builder_.CreateStore(builder_.CreateAdd(position, builder_.getInt64(1)), index);
        builder_.CreateBr(loop);
        builder_.SetInsertPoint(done);
        emit_print_text("]");
        return;
    }
    if (record->underlying.has_value()) {
        if (record->declaration_kind == TypeDecl::Kind::NewType) {
            emit_print_text(expression.name + "(");
        }
        emit_print_child(*record->underlying, value, nested);
        if (record->declaration_kind == TypeDecl::Kind::NewType)
            emit_print_text(")");
        return;
    }
    if (record->declaration_kind == TypeDecl::Kind::Struct) {
        emit_print_text(expression.name + "{");
        auto *object = value;
        const bool aggregate_value = !object->getType()->isPointerTy();
        if (!aggregate_value) {
            object = value;
        } else if (!is_copy_type(type)) {
            object = builder_.CreateAlloca(storage_type(type));
            builder_.CreateStore(value, object);
        }
        for (unsigned index = 0; index < record->fields.size(); ++index) {
            const auto &field = record->fields[index];
            if (index != 0)
                emit_print_text(", ");
            emit_print_text(field.name + ": ");
            auto *field_value = aggregate_value
                ? builder_.CreateExtractValue(value, { index })
                : builder_.CreateLoad(argument_type(field.type),
                      builder_.CreateStructGEP(storage_type(type), object, index));
            emit_print_child(field.type, field_value, true);
        }
        emit_print_text("}");
        return;
    }
    if (record->declaration_kind == TypeDecl::Kind::Enum) {
        auto *object = value->getType()->isPointerTy() ? value : nullptr;
        auto *tag = enum_tag(type, value);
        auto *done = BasicBlock::Create(context_, "print.enum.done", current_function_);
        auto *dispatch = builder_.CreateSwitch(tag, done,
            static_cast<unsigned>(record->variants.size()));
        for (unsigned index = 0; index < record->variants.size(); ++index) {
            const auto &variant = record->variants[index];
            auto *case_block = BasicBlock::Create(context_, "print.enum.variant", current_function_);
            dispatch->addCase(builder_.getInt32(index), case_block);
            builder_.SetInsertPoint(case_block);
            emit_print_text(expression.name + "." + variant.name);
            if (variant.payload.has_value()) {
                emit_print_text("(");
                if (object == nullptr)
                    object = enum_address(type, value);
                auto *address = enum_payload_address(type, object);
                emit_print_child(*variant.payload,
                    builder_.CreateLoad(argument_type(*variant.payload), address), true);
                emit_print_text(")");
            }
            builder_.CreateBr(done);
        }
        builder_.SetInsertPoint(done);
        return;
    }
    result_.diagnostics.push_back("print has no formatter for type `" + expression.name + "`");
}

void LlvmBackend::lower_instruction(const MirInstruction &instruction)
{
    Value *result = nullptr;
    const auto operand = [&](std::size_t index) -> Value * {
        return index < instruction.operands.size()
            ? typed_value(instruction.operands[index], instruction.type)
            : undef(argument_type(instruction.type));
    };
    switch (instruction.opcode) {
    case MirOpcode::Constant:
        result = constant(instruction.type, instruction.text);
        break;
    case MirOpcode::Copy:
    case MirOpcode::Read:
    case MirOpcode::Move:
    case MirOpcode::RawRead:
        if (instruction.opcode == MirOpcode::RawRead && !instruction.operands.empty()) {
            result = builder_.CreateLoad(argument_type(instruction.type),
                typed_value(instruction.operands.front(), instruction.type));
        } else if ((instruction.opcode == MirOpcode::Move
                       || instruction.opcode == MirOpcode::Copy)
            && instruction.variant.has_value()
            && !instruction.slots.empty() && current_mir_ != nullptr) {
            const auto source = instruction.slots.front();
            if (source < current_mir_->slots.size()) {
                const auto source_type = current_mir_->slots[source].type;
                const auto *record = semantic_type(source_type);
                if (record != nullptr && record->declaration_kind == TypeDecl::Kind::Enum) {
                    const auto *variant = variant_record(source_type, *instruction.variant);
                    if (variant != nullptr && variant->payload.has_value()) {
                        auto *enum_value = object_value(source);
                        auto *enum_object = enum_address(source_type, enum_value);
                        result = builder_.CreateLoad(argument_type(*variant->payload),
                            enum_payload_address(source_type, enum_object),
                            "enum.payload.value");
                    }
                }
            }
        } else if (!instruction.slots.empty()) {
            result = slot_value(instruction.slots.front(), instruction.type);
        }
        if (result == nullptr)
            result = undef(argument_type(instruction.type));
        break;
    case MirOpcode::BorrowShared:
    case MirOpcode::BorrowMutable:
    case MirOpcode::AddressOf:
        if (!instruction.slots.empty()) {
            const auto slot = instruction.slots.front();
            result = slot_address(slot);
            if (result != nullptr && current_mir_ != nullptr
                && slot < current_mir_->slots.size()
                && !current_mir_->slots[slot].projections.empty()
                && is_owned_type(current_mir_->slots[slot].type)) {
                result = builder_.CreateLoad(PointerType::getUnqual(context_), result);
            }
        }
        if (result == nullptr)
            result = ConstantPointerNull::get(PointerType::getUnqual(context_));
        break;
    case MirOpcode::Binary: {
        const auto left_type = !instruction.operands.empty()
                && value_type_ids_.contains(instruction.operands[0])
            ? value_type_ids_.at(instruction.operands[0])
            : instruction.type;
        const auto right_type = instruction.operands.size() > 1
                && value_type_ids_.contains(instruction.operands[1])
            ? value_type_ids_.at(instruction.operands[1])
            : instruction.type;
        const auto left = !instruction.operands.empty()
            ? typed_value(instruction.operands[0], left_type)
            : undef(argument_type(left_type));
        const auto right = instruction.operands.size() > 1
            ? typed_value(instruction.operands[1], right_type)
            : undef(argument_type(right_type));
        if (instruction.text == "+")
            result = builder_.CreateAdd(left, right);
        else if (instruction.text == "-")
            result = builder_.CreateSub(left, right);
        else if (instruction.text == "*")
            result = builder_.CreateMul(left, right);
        else if (instruction.text == "==")
            result = builder_.CreateICmpEQ(left, right);
        else if (instruction.text == "!=")
            result = builder_.CreateICmpNE(left, right);
        else if (instruction.text == "<")
            result = builder_.CreateICmpSLT(left, right);
        else if (instruction.text == "<=")
            result = builder_.CreateICmpSLE(left, right);
        else if (instruction.text == ">")
            result = builder_.CreateICmpSGT(left, right);
        else if (instruction.text == ">=")
            result = builder_.CreateICmpSGE(left, right);
    }
        if (result == nullptr)
            result = undef(argument_type(instruction.type));
        break;
    case MirOpcode::Unary:
        if (instruction.text == "-")
            result = builder_.CreateNeg(operand(0));
        else if (instruction.text == "!")
            result = builder_.CreateNot(operand(0));
        else
            result = operand(0);
        break;
    case MirOpcode::Convert:
        result = coerce(operand(0), argument_type(instruction.type));
        break;
    case MirOpcode::Call:
        if (instruction.callee.has_value()) {
            const auto found = functions_.find(*instruction.callee);
            if (found != functions_.end()) {
                auto *callee = found->second;
                const auto &abi = function_abis_.at(*instruction.callee);
                std::vector<Value *> arguments;
                AllocaInst *sret_slot = nullptr;
                if (abi.has_sret) {
                    sret_slot = create_alloca(sret_storage_type(abi.result),
                        abi.result.alignment, "sret.result");
                    arguments.push_back(sret_slot);
                }
                for (std::size_t index = 0; index < instruction.operands.size(); ++index) {
                    if (index >= abi.parameters.size())
                        break;
                    const auto &parameter = abi.parameters[index];
                    auto *argument = typed_value(instruction.operands[index], parameter.type);
                    if (parameter.kind == ABIKind::OwnedPointer) {
                        argument = ensure_owned_heap(parameter.type, argument);
                        arguments.push_back(coerce(argument, parameter.llvm_type));
                    } else if (parameter.kind == ABIKind::ByVal) {
                        auto *temporary = create_alloca(storage_type(parameter.type),
                            parameter.alignment, "byval.argument");
                        builder_.CreateStore(coerce(argument, storage_type(parameter.type)), temporary);
                        arguments.push_back(temporary);
                    } else {
                        arguments.push_back(coerce(argument, parameter.llvm_type));
                    }
                }
                auto *call = builder_.CreateCall(callee, arguments);
                unsigned call_parameter_index = abi.has_sret ? 1 : 0;
                if (abi.has_sret) {
                    call->addParamAttr(0, Attribute::StructRet);
                    call->addParamAttr(0, Attribute::getWithStructRetType(context_, sret_storage_type(abi.result)));
                    call->addParamAttr(0, Attribute::getWithAlignment(context_, Align(abi.result.alignment)));
                }
                for (const auto &parameter : abi.parameters) {
                    if (parameter.kind == ABIKind::ByVal) {
                        call->addParamAttr(call_parameter_index,
                            Attribute::getWithByValType(context_, storage_type(parameter.type)));
                        call->addParamAttr(call_parameter_index,
                            Attribute::getWithAlignment(context_, Align(parameter.alignment)));
                    } else if (parameter.kind == ABIKind::BorrowPointer) {
                        if (parameter.verified_noalias) {
                            call->addParamAttr(call_parameter_index, Attribute::NoAlias);
                        } else if (parameter.verified_readonly) {
                            call->addParamAttr(call_parameter_index, Attribute::ReadOnly);
                        }
                    } else if (parameter.kind == ABIKind::OwnedPointer) {
                        call->addParamAttr(call_parameter_index,
                            Attribute::getWithAlignment(context_, Align(module_.getDataLayout().getABITypeAlign(PointerType::getUnqual(context_)).value())));
                    }
                    ++call_parameter_index;
                }
                if (abi.has_sret && sret_slot != nullptr) {
                    result = builder_.CreateLoad(sret_storage_type(abi.result), sret_slot,
                        "sret.value");
                    if (is_owned_type(instruction.type))
                        mark_pointer(result, true);
                } else if (!call->getType()->isVoidTy()) {
                    result = call;
                    if (is_named_handle(instruction.type))
                        mark_pointer(result, true);
                }
            }
        }
        if (result == nullptr)
            result = undef(argument_type(instruction.type));
        break;
    case MirOpcode::Print:
        if (instruction.print_type.has_value()) {
            const auto source_type = *instruction.print_type;
            Value *source = nullptr;
            if (!instruction.slots.empty())
                source = slot_value(instruction.slots.front(), source_type);
            else if (!instruction.operands.empty())
                source = typed_value(instruction.operands.front(), source_type);
            if (source != nullptr) {
                auto *saved_stack = builder_.CreateStackSave();
                auto *buffer = builder_.CreateAlloca(
                    ArrayType::get(builder_.getInt8Ty(), print_buffer_capacity), nullptr,
                    "print.buffer");
                auto *position = builder_.CreateAlloca(builder_.getInt64Ty(), nullptr,
                    "print.position");
                auto *failed = builder_.CreateAlloca(builder_.getInt1Ty(), nullptr,
                    "print.failed");
                builder_.CreateStore(builder_.getInt64(0), position);
                builder_.CreateStore(builder_.getFalse(), failed);
                auto *formatter = print_function(source_type, false);
                builder_.CreateCall(formatter, { source, buffer, position, failed });
                auto *previous_buffer = print_buffer_;
                auto *previous_position = print_position_;
                auto *previous_failed = print_failed_;
                print_buffer_ = buffer;
                print_position_ = position;
                print_failed_ = failed;
                emit_print_text("\n");
                print_buffer_ = previous_buffer;
                print_position_ = previous_position;
                print_failed_ = previous_failed;
                auto *remaining = builder_.CreateLoad(builder_.getInt64Ty(), position);
                auto *flush = BasicBlock::Create(context_, "print.final.flush", current_function_);
                auto *done = BasicBlock::Create(context_, "print.final.done", current_function_);
                builder_.CreateCondBr(builder_.CreateAnd(
                                          builder_.CreateICmpNE(remaining, builder_.getInt64(0)),
                                          builder_.CreateNot(builder_.CreateLoad(builder_.getInt1Ty(), failed))),
                    flush, done);
                builder_.SetInsertPoint(flush);
                builder_.CreateCall(module_.getFunction("ryo_write_stdout"),
                    { buffer, remaining });
                builder_.CreateBr(done);
                builder_.SetInsertPoint(done);
                builder_.CreateStackRestore(saved_stack);
            }
        }
        result = undef(argument_type(instruction.type));
        break;
    case MirOpcode::Allocate:
        if (!instruction.operands.empty()) {
            auto *source = value(instruction.operands.front(), instruction.type);
            if (source != nullptr && !source->getType()->isPointerTy()) {
                result = heap_alloc(instruction.type);
                builder_.CreateStore(coerce(source, storage_type(instruction.type)), result);
                mark_pointer(result, true);
            } else if (source != nullptr && pointer_is_heap(source)) {
                result = source;
            } else {
                result = move_object_to_heap(instruction.type, source);
            }
        }
        if (result == nullptr)
            result = heap_alloc(instruction.type);
        mark_pointer(result, true);
        if (!instruction.operands.empty()) {
            const auto source = value(instruction.operands.front(), instruction.type);
            if (const auto known = known_enum_variants_.find(source);
                known != known_enum_variants_.end())
                known_enum_variants_[result] = known->second;
        }
        break;
    case MirOpcode::ConstructStruct:
    case MirOpcode::ConstructEnum: {
        if (is_copy_type(instruction.type)
            && instruction.opcode == MirOpcode::ConstructStruct) {
            auto *storage = storage_type(instruction.type);
            Value *copy = UndefValue::get(storage);
            if (isa<StructType>(storage)) {
                auto *structure = cast<StructType>(storage);
                for (std::size_t index = 0; index < instruction.operands.size()
                    && index < structure->getNumElements();
                    ++index) {
                    const auto field_type = index < instruction.members.size()
                        ? field_record(instruction.type, instruction.members[index])
                        : nullptr;
                    auto *field_value = field_type == nullptr
                        ? operand(index)
                        : value(instruction.operands[index], field_type->type);
                    copy = builder_.CreateInsertValue(copy,
                        coerce(field_value, structure->getElementType(index)),
                        { static_cast<unsigned>(index) });
                }
            }
            result = copy;
            break;
        }
        auto *object = builder_.CreateAlloca(storage_type(instruction.type), nullptr, "object");
        result = object;
        mark_pointer(object, false);
        if (instruction.opcode == MirOpcode::ConstructStruct
            && instruction.type < program_.types.size()
            && program_.types[instruction.type].declaration_kind == TypeDecl::Kind::Struct
            && isa<StructType>(storage_type(instruction.type))) {
            auto *structure = cast<StructType>(storage_type(instruction.type));
            for (std::size_t index = 0; index < instruction.operands.size()
                && index < structure->getNumElements();
                ++index) {
                auto *field = builder_.CreateStructGEP(structure, object, index);
                const auto field_type = index < instruction.members.size()
                    ? field_record(instruction.type, instruction.members[index])
                    : nullptr;
                auto *field_value = field_type == nullptr
                    ? operand(index)
                    : value(instruction.operands[index], field_type->type);
                auto *stored = coerce(field_value, structure->getElementType(index));
                builder_.CreateStore(stored, field);
                if (stored != nullptr && stored->getType()->isPointerTy()) {
                    address_heap_[field] = pointer_is_heap(stored);
                    mark_field(object, static_cast<unsigned>(index), pointer_is_heap(stored));
                }
            }
        } else if (instruction.opcode == MirOpcode::ConstructEnum
            && instruction.type < program_.types.size()) {
            const auto tag = variant_index(instruction.type,
                instruction.variant.value_or(0))
                                 .value_or(0);
            builder_.CreateStore(ConstantInt::get(Type::getInt32Ty(context_), tag),
                enum_tag_address(instruction.type, object));
            if (!instruction.operands.empty()) {
                const auto *variant = variant_record(instruction.type,
                    instruction.variant.value_or(0));
                if (variant != nullptr && variant->payload.has_value()) {
                    auto *payload_address = enum_payload_address(instruction.type, object);
                    auto *stored = coerce(value(instruction.operands.front(), *variant->payload),
                        argument_type(*variant->payload));
                    builder_.CreateStore(stored, payload_address);
                    if (stored != nullptr && stored->getType()->isPointerTy()) {
                        address_heap_[payload_address] = pointer_is_heap(stored);
                        mark_field(object,
                            variant_index(instruction.type,
                                instruction.variant.value_or(0))
                                .value_or(0),
                            pointer_is_heap(stored));
                    }
                }
            }
            known_enum_variants_[result] = tag;
        }
        break;
    }
    case MirOpcode::Initialize:
    case MirOpcode::Assign:
    case MirOpcode::WriteField:
    case MirOpcode::RawWrite:
        if (instruction.opcode == MirOpcode::RawWrite && !instruction.operands.empty()) {
            auto *target = typed_value(instruction.operands.front(), instruction.type);
            auto *stored = instruction.operands.size() > 1
                ? typed_value(instruction.operands.back(), instruction.type)
                : nullptr;
            if (target != nullptr && stored != nullptr)
                builder_.CreateStore(stored, target);
        } else if (instruction.destination.has_value() && !instruction.operands.empty()) {
            const auto &destination_slot = current_mir_->slots[instruction.destination.value()];
            auto *pointer = destination_slot.projections.empty()
                ? static_cast<Value *>(slot_pointer(instruction.destination.value()))
                : slot_address(instruction.destination.value());
            if (pointer != nullptr) {
                auto *stored = instruction.operands.empty()
                    ? nullptr
                    : values_.contains(instruction.operands.back())
                    ? values_.at(instruction.operands.back())
                    : nullptr;
                stored = coerce(stored, slot_value_type(destination_slot));
                builder_.CreateStore(stored, pointer);
                if (stored != nullptr && stored->getType()->isPointerTy()) {
                    address_heap_[pointer] = pointer_is_heap(stored);
                    if (destination_slot.projections.empty()) {
                        slot_objects_[*instruction.destination] = stored;
                    }
                }
            }
        }
        break;
    case MirOpcode::Drop:
    case MirOpcode::Release:
        if (!instruction.slots.empty()) {
            const auto slot = instruction.slots.front();
            if (slot < current_mir_->slots.size() && is_named_handle(current_mir_->slots[slot].type)) {
                emit_destroy_object(current_mir_->slots[slot].type, object_value(slot),
                    current_mir_->slots[slot].storage == MirStorageKind::Heap);
            }
        }
        break;
    case MirOpcode::ReadField:
    case MirOpcode::ReborrowShared:
    case MirOpcode::ReborrowMutable:
        if (!instruction.slots.empty())
            result = instruction.opcode == MirOpcode::ReadField
                ? slot_address(instruction.slots.front())
                : slot_value(instruction.slots.front(), instruction.type);
        if (result != nullptr)
            mark_pointer(result, true);
        break;
    case MirOpcode::TestEnumTag:
        if (!instruction.slots.empty() && current_mir_ != nullptr) {
            auto *object = object_value(instruction.slots.front());
            const auto enum_type = current_mir_->slots[instruction.slots.front()].type;
            if (const auto known = known_enum_variants_.find(object);
                known != known_enum_variants_.end()) {
                result = builder_.getInt1(known->second
                    == variant_index(enum_type, instruction.variant.value_or(0)).value_or(0));
                break;
            }
            auto *tag = enum_tag(enum_type, object);
            result = builder_.CreateICmpEQ(tag, ConstantInt::get(Type::getInt32Ty(context_), variant_index(enum_type, instruction.variant.value_or(0)).value_or(0)));
        }
        break;
    }
    if (instruction.destination.has_value()
        && instruction.opcode != MirOpcode::Initialize
        && instruction.opcode != MirOpcode::Assign
        && instruction.opcode != MirOpcode::WriteField
        && instruction.opcode != MirOpcode::RawWrite
        && instruction.opcode != MirOpcode::Drop
        && instruction.opcode != MirOpcode::Release) {
        store_result(instruction, result);
    }
    save_result(instruction, result);
}

void LlvmBackend::add_phi_incoming(const MirFunction &function)
{
    for (const auto &block : function.blocks) {
        if (!block.terminator.has_value())
            continue;
        for (const auto &edge : block.terminator->successors) {
            auto target = blocks_.find(edge.target);
            if (target == blocks_.end())
                continue;
            const auto target_mir = std::find_if(function.blocks.begin(), function.blocks.end(),
                [&](const MirBlock &candidate) { return candidate.id == edge.target; });
            if (target_mir == function.blocks.end())
                continue;
            std::size_t index = 0;
            for (auto &instruction : *target->second) {
                auto *phi = dyn_cast<PHINode>(&instruction);
                if (phi == nullptr)
                    break;
                if (index < edge.arguments.size() && index < target_mir->parameters.size()) {
                    phi->addIncoming(value(edge.arguments[index],
                                         target_mir->parameters[index].type),
                        blocks_.at(block.id));
                }
                ++index;
            }
        }
    }
}

void LlvmBackend::lower_terminator(const MirTerminator &terminator)
{
    switch (terminator.kind) {
    case MirTerminatorKind::Return:
        if (current_sret_ != nullptr) {
            if (!terminator.operands.empty()) {
                auto *returned = value(terminator.operands.front(), current_mir_->return_type);
                returned = ensure_owned_heap(current_mir_->return_type, returned);
                builder_.CreateStore(coerce(returned, sret_storage_type(function_abis_.at(current_mir_->id).result)), current_sret_);
            }
            emit_cleanup(terminator.cleanup_block);
            end_alloca_lifetimes();
            builder_.CreateRetVoid();
        } else if (current_function_->getReturnType()->isVoidTy() || terminator.operands.empty()) {
            emit_cleanup(terminator.cleanup_block);
            end_alloca_lifetimes();
            builder_.CreateRetVoid();
        } else {
            auto *returned = value(terminator.operands.front(), current_mir_->return_type);
            emit_cleanup(terminator.cleanup_block);
            end_alloca_lifetimes();
            builder_.CreateRet(coerce(returned, current_function_->getReturnType()));
        }
        break;
    case MirTerminatorKind::ConditionalBranch:
        if (terminator.successors.size() == 2 && !terminator.operands.empty()) {
            auto *condition = coerce(typed_value(terminator.operands.front(), 0),
                Type::getInt1Ty(context_));
            BasicBlock *true_target = nullptr;
            BasicBlock *false_target = nullptr;
            if (terminator.successors[0].cleanup_block.has_value()) {
                true_target = BasicBlock::Create(context_, "cleanup.true", current_function_);
                auto *saved = builder_.GetInsertBlock();
                builder_.SetInsertPoint(true_target);
                emit_cleanup(terminator.successors[0].cleanup_block);
                builder_.CreateBr(blocks_.at(terminator.successors[0].target));
                builder_.SetInsertPoint(saved);
            } else
                true_target = blocks_.at(terminator.successors[0].target);
            if (terminator.successors[1].cleanup_block.has_value()) {
                false_target = BasicBlock::Create(context_, "cleanup.false", current_function_);
                auto *saved = builder_.GetInsertBlock();
                builder_.SetInsertPoint(false_target);
                emit_cleanup(terminator.successors[1].cleanup_block);
                builder_.CreateBr(blocks_.at(terminator.successors[1].target));
                builder_.SetInsertPoint(saved);
            } else
                false_target = blocks_.at(terminator.successors[1].target);
            builder_.CreateCondBr(condition, true_target, false_target);
        } else
            builder_.CreateUnreachable();
        break;
    case MirTerminatorKind::Branch:
        if (!terminator.successors.empty()) {
            const auto &edge = terminator.successors.front();
            if (!edge.cleanup_block.has_value()) {
                builder_.CreateBr(blocks_.at(edge.target));
            } else {
                auto *cleanup = BasicBlock::Create(context_, "cleanup.edge", current_function_);
                builder_.CreateBr(cleanup);
                builder_.SetInsertPoint(cleanup);
                emit_cleanup(edge.cleanup_block);
                builder_.CreateBr(blocks_.at(edge.target));
            }
        } else
            builder_.CreateUnreachable();
        break;
    case MirTerminatorKind::Switch:
        if (terminator.successors.empty() || terminator.operands.empty()) {
            builder_.CreateUnreachable();
            break;
        }
        {
            const auto type_found = value_type_ids_.find(terminator.operands.front());
            const auto enum_type = type_found == value_type_ids_.end()
                ? TypeId { 0 }
                : type_found->second;
            auto *object = value(terminator.operands.front(), enum_type);
            if (const auto known = known_enum_variants_.find(object);
                known != known_enum_variants_.end()) {
                const auto matching = std::find_if(terminator.successors.begin(),
                    terminator.successors.end(), [&](const MirEdge &edge) {
                        return variant_index(enum_type, edge.variant.value_or(0)).value_or(0)
                            == known->second;
                    });
                if (matching == terminator.successors.end()) {
                    builder_.CreateUnreachable();
                    break;
                }
                if (!matching->cleanup_block.has_value()) {
                    builder_.CreateBr(blocks_.at(matching->target));
                    break;
                }
                auto *cleanup = BasicBlock::Create(context_, "cleanup.variant", current_function_);
                builder_.CreateBr(cleanup);
                builder_.SetInsertPoint(cleanup);
                emit_cleanup(matching->cleanup_block);
                builder_.CreateBr(blocks_.at(matching->target));
                break;
            }
            auto *tag = enum_tag(enum_type, object);
            auto *switch_inst = builder_.CreateSwitch(tag,
                blocks_.at(terminator.successors.front().target),
                static_cast<unsigned>(terminator.successors.size()));
            for (const auto &edge : terminator.successors) {
                const auto index = variant_index(enum_type, edge.variant.value_or(0));
                if (!index.has_value())
                    continue;
                auto *target = edge.cleanup_block.has_value()
                    ? BasicBlock::Create(context_, "cleanup.variant", current_function_)
                    : blocks_.at(edge.target);
                if (edge.cleanup_block.has_value()) {
                    auto *saved = builder_.GetInsertBlock();
                    builder_.SetInsertPoint(target);
                    emit_cleanup(edge.cleanup_block);
                    builder_.CreateBr(blocks_.at(edge.target));
                    builder_.SetInsertPoint(saved);
                }
                switch_inst->addCase(ConstantInt::get(Type::getInt32Ty(context_), *index), target);
            }
        }
        break;
    case MirTerminatorKind::Panic:
    case MirTerminatorKind::Abort:
        emit_cleanup(terminator.cleanup_block);
        end_alloca_lifetimes();
        builder_.CreateCall(module_.getFunction("ryo_panic_abort"));
        builder_.CreateUnreachable();
        break;
    case MirTerminatorKind::Unreachable:
        builder_.CreateUnreachable();
        break;
    }
}

void LlvmBackend::lower_function(const MirFunction &function)
{
    current_mir_ = &function;
    current_function_ = functions_.at(function.id);
    current_sret_ = nullptr;
    values_.clear();
    value_type_ids_.clear();
    slots_.clear();
    pointer_heap_.clear();
    address_heap_.clear();
    object_fields_heap_.clear();
    known_enum_variants_.clear();
    lifetimed_allocas_.clear();
    slot_objects_.clear();
    blocks_.clear();
    for (const auto &block : function.blocks) {
        blocks_[block.id] = BasicBlock::Create(context_, "bb" + std::to_string(block.id), current_function_);
    }
    create_slots(function);
    builder_.SetInsertPoint(&current_function_->getEntryBlock());
    bind_parameters(function);
    for (const auto &block : function.blocks) {
        builder_.SetInsertPoint(blocks_.at(block.id));
        for (const auto &parameter : block.parameters) {
            auto *phi = builder_.CreatePHI(argument_type(parameter.type),
                static_cast<unsigned>(std::max<std::size_t>(1, function.blocks.size())),
                "value_" + std::to_string(parameter.value));
            values_[parameter.value] = phi;
            value_type_ids_[parameter.value] = parameter.type;
        }
        for (const auto &instruction : block.instructions)
            lower_instruction(instruction);
        if (!block.terminator.has_value())
            builder_.CreateUnreachable();
        else
            lower_terminator(*block.terminator);
    }
    add_phi_incoming(function);
    lifetimed_allocas_.clear();
    current_mir_ = nullptr;
    current_sret_ = nullptr;
}

} // namespace ryo::compiler
