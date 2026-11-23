#include <ryo/compiler/llvm_backend.hpp>

#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/FileSystem.h>

#include <algorithm>
#include <functional>
#include <limits>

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
    initialize_effect_dispatch();
    declare_runtime();
    for (const auto &function : program_.functions) {
        declare_function(function);
    }
    for (const auto &function : program_.functions)
        if (function.has_continuation)
            declare_continuation(function);
    for (const auto &function : program_.functions) {
        lower_function(function);
    }
    for (const auto &function : program_.functions)
        if (function.has_continuation)
            lower_continuation(function);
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

std::string LlvmBackend::dispatch_key(TypeId effect, std::string_view operation) const
{
    return std::to_string(effect) + ":" + std::string(operation);
}

std::size_t LlvmBackend::dispatch_slot(TypeId effect, std::string_view operation) const
{
    const auto found = effect_dispatch_slots_.find(dispatch_key(effect, operation));
    return found == effect_dispatch_slots_.end() ? std::numeric_limits<std::size_t>::max()
                                                  : found->second;
}

void LlvmBackend::initialize_effect_dispatch()
{
    std::vector<std::string> keys;
    for (const auto &function : program_.functions) {
        for (const auto &block : function.blocks) {
            for (const auto &instruction : block.instructions) {
                if (instruction.opcode == MirOpcode::Perform
                    && instruction.effect_type.has_value()
                    && instruction.effect_operation.has_value()) {
                    keys.push_back(dispatch_key(*instruction.effect_type,
                        *instruction.effect_operation));
                }
                if (instruction.opcode == MirOpcode::HandleBegin) {
                    for (const auto &binding : instruction.handler_bindings) {
                        for (const auto &operation : binding.operations)
                            keys.push_back(dispatch_key(binding.effect_type, operation.name));
                    }
                }
            }
        }
    }
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    for (std::size_t index = 0; index < keys.size(); ++index)
        effect_dispatch_slots_.emplace(keys[index], index);

    effect_dispatch_entry_type_ = StructType::create(context_, "ryo.effect.dispatch.entry");
    effect_dispatch_entry_type_->setBody({ PointerType::getUnqual(context_),
        PointerType::getUnqual(context_), PointerType::getUnqual(context_),
        PointerType::getUnqual(context_), PointerType::getUnqual(context_),
        Type::getInt64Ty(context_) }, false);
    effect_dispatch_context_type_ = ArrayType::get(effect_dispatch_entry_type_,
        static_cast<unsigned>(std::max<std::size_t>(1, keys.size())));
}

Function *LlvmBackend::handler_wrapper(FunctionId handler)
{
    if (const auto found = handler_wrappers_.find(handler); found != handler_wrappers_.end())
        return found->second;
    const auto *source = mir_function(handler);
    const auto function = functions_.find(handler);
    if (source == nullptr || function == functions_.end())
        return nullptr;
    auto *pointer = PointerType::getUnqual(context_);
    auto *wrapper_type = FunctionType::get(Type::getVoidTy(context_),
        { pointer, pointer, pointer, pointer }, false);
    auto *wrapper = Function::Create(wrapper_type, GlobalValue::InternalLinkage,
        "ryo_handler_" + std::to_string(handler), module_);
    handler_wrappers_.emplace(handler, wrapper);

    auto *entry = BasicBlock::Create(context_, "entry", wrapper);
    IRBuilder<> builder(entry);
    const auto &abi = function_abis_.at(handler);
    const auto wrapper_arguments = wrapper->args();
    auto argument_iterator = wrapper_arguments.begin();
    Value *receiver_pointer = &*argument_iterator++;
    Value *arguments_pointer = &*argument_iterator++;
    Value *invocation = &*argument_iterator++;
    Value *effect_context = &*argument_iterator++;
    auto *invocation_type = ArrayType::get(pointer, 6);
    auto *handler_result_field = builder.CreateInBoundsGEP(invocation_type, invocation,
        { builder.getInt32(0), builder.getInt32(4) });
    auto *status_field = builder.CreateInBoundsGEP(invocation_type, invocation,
        { builder.getInt32(0), builder.getInt32(5) });
    auto *handler_result = builder.CreateLoad(pointer, handler_result_field);
    auto *status = builder.CreateLoad(pointer, status_field);
    std::vector<Value *> call_arguments { effect_context, invocation,
        ConstantPointerNull::get(pointer), ConstantPointerNull::get(pointer),
        status };
    AllocaInst *sret = nullptr;
    if (abi.has_sret) {
        sret = builder.CreateAlloca(sret_storage_type(abi.result), nullptr, "handler.sret");
        call_arguments.insert(call_arguments.begin(), sret);
    }
    const auto argv_type = ArrayType::get(pointer,
        static_cast<unsigned>(std::max<std::size_t>(1, source->parameter_slots.size())));
    for (std::size_t index = 0; index < source->parameter_slots.size(); ++index) {
        const auto slot = source->parameter_slots[index];
        const auto type = source->slots[slot].type;
        const auto &parameter = abi.parameters[index];
        Value *storage_pointer = nullptr;
        if (index == 0) {
            storage_pointer = receiver_pointer;
        } else {
            auto *slot_pointer = builder.CreateInBoundsGEP(argv_type, arguments_pointer,
                { builder.getInt32(0), builder.getInt32(static_cast<unsigned>(index - 1)) },
                "handler.argument.pointer");
            storage_pointer = builder.CreateLoad(pointer, slot_pointer);
        }
        if (parameter.kind == ABIKind::ByVal) {
            call_arguments.push_back(storage_pointer);
        } else {
            auto *loaded = builder.CreateLoad(argument_type(type), storage_pointer,
                "handler.argument");
            call_arguments.push_back(coerce(loaded, parameter.llvm_type));
        }
    }
    auto *call = builder.CreateCall(function->second, call_arguments);
    auto *status_type = StructType::get(Type::getInt1Ty(context_), pointer);
    auto *suspended_flag = builder.CreateLoad(Type::getInt1Ty(context_),
        builder.CreateStructGEP(status_type, status, 0));
    auto *scope_field = builder.CreateInBoundsGEP(invocation_type, invocation,
        { builder.getInt32(0), builder.getInt32(2) });
    auto *scope = builder.CreateLoad(pointer, scope_field);
    auto *suspended_target = builder.CreateLoad(pointer,
        builder.CreateStructGEP(status_type, status, 1));
    auto *suspended = builder.CreateAnd(suspended_flag,
        builder.CreateICmpEQ(scope, suspended_target));
    auto *store_result_block = BasicBlock::Create(context_, "handler.result.store", wrapper);
    auto *finish = BasicBlock::Create(context_, "handler.result.finish", wrapper);
    builder.CreateCondBr(suspended, finish, store_result_block);
    builder.SetInsertPoint(store_result_block);
    if (abi.has_sret && sret != nullptr) {
        builder.CreateMemCpy(handler_result, Align(abi.result.alignment),
            sret, Align(abi.result.alignment),
            module_.getDataLayout().getTypeAllocSize(sret_storage_type(abi.result)));
    } else if (!call->getType()->isVoidTy()) {
        builder.CreateStore(call, handler_result);
    }
    builder.CreateBr(finish);
    builder.SetInsertPoint(finish);
    builder.CreateRetVoid();
    return wrapper;
}

Function *LlvmBackend::native_handler_wrapper(const NativeImplementation &implementation,
    TypeId effect, std::string_view operation)
{
    const auto *effect_type = mir_type(effect);
    if (effect_type == nullptr)
        return nullptr;
    const auto method = std::find_if(effect_type->interface_methods.begin(),
        effect_type->interface_methods.end(),
        [&](const auto &candidate) { return candidate.name == operation; });
    if (method == effect_type->interface_methods.end())
        return nullptr;
    for (const auto index : implementation.argument_indices) {
        if (index >= method->parameter_types.size())
            return nullptr;
    }
    const auto key = implementation.symbol + "|" + std::to_string(effect) + "|"
        + std::string(operation);
    if (const auto found = native_handler_wrappers_.find(key);
        found != native_handler_wrappers_.end())
        return found->second;
    auto *pointer = PointerType::getUnqual(context_);
    auto *wrapper_type = FunctionType::get(Type::getVoidTy(context_),
        { pointer, pointer, pointer, pointer }, false);
    auto *wrapper = Function::Create(wrapper_type, GlobalValue::InternalLinkage,
        "ryo_native_effect_" + std::to_string(std::hash<std::string> { }(key)), module_);
    native_handler_wrappers_.emplace(key, wrapper);
    auto *entry = BasicBlock::Create(context_, "entry", wrapper);
    IRBuilder<> builder(entry);
    auto arguments = wrapper->args();
    auto argument = arguments.begin();
    ++argument;
    Value *argv = &*argument++;
    Value *invocation = &*argument;
    auto *invocation_type = ArrayType::get(pointer, 6);
    auto *result_pointer_field = builder.CreateInBoundsGEP(invocation_type, invocation,
        { builder.getInt32(0), builder.getInt32(3) });
    auto *result_pointer = builder.CreateLoad(pointer, result_pointer_field);
    const auto argv_type = ArrayType::get(pointer,
        static_cast<unsigned>(std::max<std::size_t>(1, method->parameter_types.size())));
    const auto load_argument = [&](unsigned index, Type *type) {
        auto *slot = builder.CreateInBoundsGEP(argv_type, argv,
            { builder.getInt32(0), builder.getInt32(index) });
        auto *storage = builder.CreateLoad(pointer, slot);
        return builder.CreateLoad(type, storage);
    };
    std::vector<Type *> native_parameter_types;
    std::vector<Value *> native_arguments;
    native_parameter_types.reserve(implementation.argument_indices.size());
    native_arguments.reserve(implementation.argument_indices.size());
    for (const auto index : implementation.argument_indices) {
        const auto type = argument_type(method->parameter_types[index]);
        native_parameter_types.push_back(type);
        native_arguments.push_back(load_argument(static_cast<unsigned>(index), type));
    }
    Type *native_return_type = Type::getVoidTy(context_);
    if (implementation.returns_value) {
        if (!method->return_type.has_value()) {
            builder.CreateCall(module_.getFunction("ryo_panic_abort"));
            builder.CreateUnreachable();
            return wrapper;
        }
        native_return_type = argument_type(*method->return_type);
    }
    const auto native = module_.getOrInsertFunction(implementation.symbol,
        FunctionType::get(native_return_type, native_parameter_types, false));
    auto *call = builder.CreateCall(native, native_arguments);
    if (implementation.returns_value)
        builder.CreateStore(call, result_pointer);
    else if (!call->getType()->isVoidTy()) {
        builder.CreateCall(module_.getFunction("ryo_panic_abort"));
        builder.CreateUnreachable();
        return wrapper;
    }
    const auto load_invocation = [&](unsigned index) {
        auto *field = builder.CreateInBoundsGEP(invocation_type, invocation,
            { builder.getInt32(0), builder.getInt32(index) });
        return builder.CreateLoad(pointer, field);
    };
    auto *callback_type = FunctionType::get(Type::getVoidTy(context_),
        { pointer, pointer, pointer, pointer }, false);
    builder.CreateCall(callback_type, load_invocation(0),
        { load_invocation(1), result_pointer, load_invocation(4), load_invocation(2) });
    builder.CreateRetVoid();
    return wrapper;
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

LlvmBackend::ABIArg LlvmBackend::classify_argument(TypeId id, const MirFunction *function,
    std::optional<SlotId> slot)
{
    ABIArg result;
    result.type = id;
    result.alignment = module_.getDataLayout().getABITypeAlign(
                                                  storage_type(id))
                           .value();
    static_cast<void>(function);
    static_cast<void>(slot);
    if (is_large_copy(id) || (is_aggregate_type(id) && !target_direct_aggregate(id))) {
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
    if (result.kind == ABIKind::ByVal) {
        result.kind = ABIKind::SRet;
        result.llvm_type = PointerType::getUnqual(context_);
        result.alignment = module_.getDataLayout().getABITypeAlign(storage_type(id)).value();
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
    if (record == nullptr || record->expression.kind != TypeExpr::Kind::Pointer)
        return id;
    if (record->expression.name.empty() && record->expression.arguments.size() == 1) {
        const auto found = find_type_id(record->expression.arguments.front());
        return found.value_or(id);
    }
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
    auto found = std::find_if(record->fields.begin(), record->fields.end(),
        [declaration](const MirField &field) { return field.declaration == declaration; });
    if (found == record->fields.end()) {
        const auto source = std::find_if(program_.declarations.begin(),
            program_.declarations.end(),
            [declaration](const MirDeclaration &candidate) {
                return candidate.id == declaration;
            });
        if (source != program_.declarations.end())
            found = std::find_if(record->fields.begin(), record->fields.end(),
                [&](const MirField &field) { return field.name == source->name; });
    }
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
    const auto source = std::find_if(program_.declarations.begin(),
        program_.declarations.end(),
        [declaration](const MirDeclaration &candidate) {
            return candidate.id == declaration;
        });
    if (source != program_.declarations.end()) {
        for (unsigned index = 0; index < record->fields.size(); ++index)
            if (record->fields[index].name == source->name)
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

bool LlvmBackend::is_aggregate_type(TypeId id) const
{
    const auto *record = semantic_type(id);
    return record != nullptr && record->expression.kind == TypeExpr::Kind::Named
        && (record->declaration_kind == TypeDecl::Kind::Struct
            || record->declaration_kind == TypeDecl::Kind::Enum);
}

Type *LlvmBackend::slot_value_type(const MirSlot &slot)
{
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
        result = PointerType::getUnqual(context_);
        break;
    case TypeExpr::Kind::Slice:
        // Slice's source representation is semantic. This backend chooses a
        // pair of pointer-sized fields, without making that layout a language
        // or ABI guarantee.
        result = StructType::get(context_, { PointerType::getUnqual(context_),
                                                IntegerType::get(context_, module_.getDataLayout().getPointerSizeInBits()) }, false);
        break;
    case TypeExpr::Kind::Named:
        if (const auto *input = layout_input(id); input != nullptr
            && (input->scalar_bits.has_value() || input->pointer_sized)) {
            result = IntegerType::get(context_, input->pointer_sized
                ? module_.getDataLayout().getPointerSizeInBits()
                : *input->scalar_bits);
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
    else if (record->expression.kind == TypeExpr::Kind::Pointer)
        result = PointerType::getUnqual(context_);
    else if (record->expression.kind == TypeExpr::Kind::Unit
        || record->expression.kind == TypeExpr::Kind::Never)
        result = Type::getVoidTy(context_);
    else if (record->expression.kind == TypeExpr::Kind::Named
        && record->underlying.has_value())
        result = value_type(*record->underlying);
    else
        result = storage_type(id);
    value_types_.emplace(id, result);
    return result;
}

Type *LlvmBackend::argument_type(TypeId id)
{
    auto *result = value_type(id);
    return result->isVoidTy() ? Type::getInt8Ty(context_) : result;
}

bool LlvmBackend::is_zero_sized(TypeId id)
{
    auto *type = storage_type(id);
    return type != nullptr && (type->isVoidTy()
        || (type->isSized()
            && module_.getDataLayout().getTypeAllocSize(type).getFixedValue() == 0));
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
    return allocation;
}

void LlvmBackend::end_alloca_lifetimes()
{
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
    return storage_type(result.type);
}

void LlvmBackend::declare_runtime()
{
    auto *ptr = PointerType::getUnqual(context_);
    module_.getOrInsertFunction("ryo_alloc",
        FunctionType::get(ptr, { Type::getInt64Ty(context_), Type::getInt64Ty(context_) }, false));
    module_.getOrInsertFunction("ryo_release",
        FunctionType::get(Type::getVoidTy(context_), { ptr }, false));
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
    auto *status_type = StructType::get(Type::getInt1Ty(context_),
        PointerType::getUnqual(context_));
    auto *status = entry_builder.CreateAlloca(status_type);
    entry_builder.CreateStore(Constant::getNullValue(status_type), status);
    auto *null_pointer = ConstantPointerNull::get(PointerType::getUnqual(context_));
    entry_builder.CreateCall(functions_.at(found->id),
        { null_pointer, null_pointer, null_pointer, null_pointer, status });
    entry_builder.CreateRet(ConstantInt::get(Type::getInt32Ty(context_), 0));
}

Function *LlvmBackend::declare_function(const MirFunction &function)
{
    auto abi = function_abi(function);
    auto *pointer = PointerType::getUnqual(context_);
    std::vector<Type *> parameters;
    if (abi.has_sret)
        parameters.push_back(pointer);
    parameters.insert(parameters.end(), 5, pointer);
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
        llvm_function->addParamAttr(parameter_index, Attribute::StructRet);
        llvm_function->addParamAttr(parameter_index,
            Attribute::getWithStructRetType(context_, sret_storage_type(abi.result)));
        llvm_function->addParamAttr(parameter_index,
            Attribute::getWithAlignment(context_, Align(abi.result.alignment)));
    }
    parameter_index = abi.has_sret ? 6 : 5;
    for (const auto &parameter : abi.parameters) {
        if (parameter.kind == ABIKind::ByVal) {
            llvm_function->addParamAttr(parameter_index, Attribute::ByVal);
            llvm_function->addParamAttr(parameter_index,
                Attribute::getWithByValType(context_, storage_type(parameter.type)));
            llvm_function->addParamAttr(parameter_index,
                Attribute::getWithAlignment(context_, Align(parameter.alignment)));
        } else if (parameter.kind == ABIKind::Direct
            && parameter.llvm_type->isPointerTy()) {
            llvm_function->addParamAttr(parameter_index,
                Attribute::getWithAlignment(context_, Align(module_.getDataLayout().getABITypeAlign(PointerType::getUnqual(context_)).value())));
        }
        ++parameter_index;
    }
    function_abis_.emplace(function.id, std::move(abi));
    functions_.emplace(function.id, llvm_function);
    return llvm_function;
}

Function *LlvmBackend::declare_continuation(const MirFunction &function)
{
    auto *pointer = PointerType::getUnqual(context_);
    auto *signature = FunctionType::get(Type::getVoidTy(context_),
        { pointer, pointer, pointer, pointer }, false);
    auto *callback = Function::Create(signature, GlobalValue::InternalLinkage,
        "ryo_continue_" + std::to_string(function.id), module_);
    continuation_functions_.emplace(function.id, callback);
    std::vector<ValueId> live_values;
    for (const auto &block : function.blocks) {
        for (const auto &parameter : block.parameters)
            live_values.push_back(parameter.value);
        for (const auto &instruction : block.instructions)
            if (instruction.result.has_value())
                live_values.push_back(*instruction.result);
    }
    std::sort(live_values.begin(), live_values.end());
    live_values.erase(std::unique(live_values.begin(), live_values.end()), live_values.end());
    continuation_frame_values_.emplace(function.id, live_values);
    std::size_t handles = 0;
    for (const auto &block : function.blocks)
        for (const auto &instruction : block.instructions)
            handles += instruction.opcode == MirOpcode::HandleBegin;
    const auto count = 5 + function.slots.size() + live_values.size() + 4 * handles;
    continuation_frame_types_.emplace(function.id,
        ArrayType::get(pointer, static_cast<unsigned>(count)));
    return callback;
}

Value *LlvmBackend::constant(TypeId id, std::string_view text)
{
    auto *type = value_type(id);
    if (type->isPointerTy() && text == "nil")
        return ConstantPointerNull::get(cast<PointerType>(type));
    if (type->isIntegerTy(1))
        return ConstantInt::get(type, text == "true");
    if (type->isIntegerTy()) {
        const bool negative = text.starts_with('-');
        const auto digits = negative ? text.substr(1) : text;
        auto value = APInt(type->getIntegerBitWidth(), StringRef(digits), 10);
        if (negative)
            value = -value;
        return ConstantInt::get(context_, value);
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
    if (lowering_continuation_) {
        const auto slot = value_slots_.find(id);
        if (slot != value_slots_.end())
            return builder_.CreateLoad(argument_type(fallback_type), slot->second,
                "continuation.value");
    }
    const auto found = values_.find(id);
    auto *expected = argument_type(fallback_type);
    return found == values_.end() ? undef(expected) : coerce(found->second, expected);
}

Value *LlvmBackend::typed_value(ValueId id, TypeId fallback_type)
{
    const auto found = value_type_ids_.find(id);
    return value(id, found == value_type_ids_.end() ? fallback_type : found->second);
}

Value *LlvmBackend::slot_pointer(SlotId id)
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
        if (!slot.pointer_value.has_value())
            return nullptr;
        address = value(*slot.pointer_value, current_type);
        projection_start = 1;
        current_type = pointee_type(current_type);
    } else {
        address = root_alloca;
    }
    if (address == nullptr)
        return nullptr;
    for (std::size_t index = projection_start; index < slot.projections.size(); ++index) {
        const auto &projection = slot.projections[index];
        current_type = pointee_type(current_type);
        const auto *record = semantic_type(current_type);
        if (projection.kind == LocationProjection::Kind::Index) {
            if (record == nullptr || record->expression.kind != TypeExpr::Kind::Slice
                || !projection.index.has_value() || record->expression.arguments.size() != 1)
                return nullptr;
            const auto element = find_type_id(record->expression.arguments.front());
            const auto index_type = value_type_ids_.find(*projection.index);
            if (!element.has_value() || index_type == value_type_ids_.end())
                return nullptr;
            auto *data_address = builder_.CreateStructGEP(storage_type(current_type), address, 0,
                "slice.ptr");
            auto *length_address = builder_.CreateStructGEP(storage_type(current_type), address, 1,
                "slice.len");
            auto *length = builder_.CreateLoad(
                IntegerType::get(context_, module_.getDataLayout().getPointerSizeInBits()),
                length_address, "slice.length");
            auto *index_integer = typed_value(*projection.index, index_type->second);
            const auto comparison_bits = std::max(
                cast<IntegerType>(index_integer->getType())->getBitWidth(),
                cast<IntegerType>(length->getType())->getBitWidth());
            auto *comparison_type = IntegerType::get(context_, comparison_bits);
            auto *checked_index = builder_.CreateZExtOrTrunc(index_integer,
                comparison_type, "slice.index.checked");
            auto *checked_length = builder_.CreateZExtOrTrunc(length,
                comparison_type, "slice.length.checked");
            auto *in_bounds = builder_.CreateICmpULT(checked_index, checked_length,
                "slice.index.in_bounds");
            const auto *index_layout = layout_input(index_type->second);
            if (index_layout != nullptr
                && index_layout->scalar_signed.value_or(false)) {
                auto *nonnegative = builder_.CreateICmpSGE(index_integer,
                    ConstantInt::get(index_integer->getType(), 0),
                    "slice.index.nonnegative");
                in_bounds = builder_.CreateAnd(nonnegative, in_bounds,
                    "slice.index.valid");
            }
            auto *access = BasicBlock::Create(context_, "slice.index.access", current_function_);
            auto *failure = BasicBlock::Create(context_, "slice.index.panic", current_function_);
            builder_.CreateCondBr(in_bounds, access, failure);
            builder_.SetInsertPoint(failure);
            end_alloca_lifetimes();
            builder_.CreateCall(module_.getFunction("ryo_panic_abort"));
            builder_.CreateUnreachable();
            builder_.SetInsertPoint(access);
            auto *data = builder_.CreateLoad(PointerType::getUnqual(context_), data_address,
                "slice.data");
            auto *index_value = index_integer;
            if (is_zero_sized(*element))
                address = data;
            else
                address = builder_.CreateInBoundsGEP(argument_type(*element), data,
                    index_value, "slice.index");
            current_type = *element;
        } else if (projection.kind == LocationProjection::Kind::Field) {
            const auto field = field_index(current_type, projection.declaration);
            if (!field.has_value() || record == nullptr
                || (record->declaration_kind != TypeDecl::Kind::Struct
                    && record->expression.kind != TypeExpr::Kind::Slice))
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
            if (!slot.pointer_value.has_value())
                return nullptr;
            address = value(*slot.pointer_value, current_type);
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
    if (is_zero_sized(type))
        return Constant::getNullValue(argument_type(type));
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
    if (abi.has_sret)
        current_sret_ = &*argument++;
    else
        current_sret_ = nullptr;
    builder_.CreateStore(&*argument++, effect_context_slot_);
    std::advance(argument, 4);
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
    if (const auto slot = value_slots_.find(*instruction.result);
        slot != value_slots_.end())
        builder_.CreateStore(coerce(result, argument_type(instruction.type)), slot->second);
    values_[*instruction.result] = result;
    value_type_ids_[*instruction.result] = instruction.type;
}

Value *LlvmBackend::object_value(SlotId slot)
{
    if (current_mir_ == nullptr || slot >= current_mir_->slots.size())
        return nullptr;
    return slot_value(slot, current_mir_->slots[slot].type);
}

Value *LlvmBackend::object_address(SlotId slot)
{
    if (current_mir_ == nullptr || slot >= current_mir_->slots.size())
        return nullptr;
    return slot_address(slot);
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
    if (is_zero_sized(destination.type))
        return;
    auto *stored = coerce(result, slot_value_type(destination));
    builder_.CreateStore(stored, address);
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
    if (expression.kind != TypeExpr::Kind::Named)
        return;
    if (const auto *input = layout_input(type); input != nullptr
        && (input->scalar_bits.has_value() || input->pointer_sized)
        && !input->scalar_boolean) {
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
    case MirOpcode::Read:
    case MirOpcode::PointerRead:
        if (instruction.opcode == MirOpcode::PointerRead && !instruction.operands.empty()) {
            result = builder_.CreateLoad(argument_type(instruction.type),
                typed_value(instruction.operands.front(), instruction.type));
        } else if (instruction.variant.has_value() && !instruction.operands.empty()) {
            const auto *variant = variant_record(instruction.slots.empty()
                    ? instruction.type
                    : current_mir_->slots[instruction.slots.front()].type,
                *instruction.variant);
            if (variant != nullptr && variant->payload.has_value()) {
                const auto enum_type = instruction.slots.empty()
                    ? instruction.type
                    : current_mir_->slots[instruction.slots.front()].type;
                auto *source = instruction.slots.empty()
                    ? typed_value(instruction.operands.front(), enum_type)
                    : slot_value(instruction.slots.front(), enum_type);
                auto *object = enum_address(enum_type, source);
                auto *payload = enum_payload_address(enum_type, object);
                result = builder_.CreateLoad(argument_type(instruction.type), payload);
            }
        } else if (!instruction.slots.empty()) {
            result = slot_value(instruction.slots.front(), instruction.type);
        }
        if (result == nullptr)
            result = undef(argument_type(instruction.type));
        break;
    case MirOpcode::AddressOf:
        if (!instruction.slots.empty()) {
            const auto slot = instruction.slots.front();
            result = slot_address(slot);
        }
        if (result == nullptr)
            result = ConstantPointerNull::get(PointerType::getUnqual(context_));
        break;
    case MirOpcode::TypeSize:
    case MirOpcode::TypeAlignment:
        if (!instruction.type_arguments.empty()) {
            const auto queried_type = instruction.type_arguments.front();
            auto *layout_type = storage_type(queried_type);
            std::uint64_t layout_value = 0;
            if (instruction.opcode == MirOpcode::TypeAlignment) {
                layout_value = layout_type->isVoidTy()
                    ? 1
                    : module_.getDataLayout().getABITypeAlign(layout_type).value();
            } else if (!layout_type->isVoidTy()) {
                layout_value = module_.getDataLayout().getTypeAllocSize(layout_type)
                    .getFixedValue();
            }
            result = ConstantInt::get(cast<IntegerType>(argument_type(instruction.type)),
                layout_value);
        }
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
        const auto *integer = semantic_type(left_type);
        const bool signed_integer = integer != nullptr && integer->layout.has_value()
            && integer->layout->scalar_signed.value_or(false);
        if (instruction.text == "+")
            result = builder_.CreateAdd(left, right);
        else if (instruction.text == "-")
            result = builder_.CreateSub(left, right);
        else if (instruction.text == "*")
            result = builder_.CreateMul(left, right);
        else if (instruction.text == "&")
            result = builder_.CreateAnd(left, right);
        else if (instruction.text == "|")
            result = builder_.CreateOr(left, right);
        else if (instruction.text == "^")
            result = builder_.CreateXor(left, right);
        else if (instruction.text == "<<" || instruction.text == ">>") {
            const auto *count_type = semantic_type(right_type);
            const bool signed_count = count_type != nullptr
                && count_type->layout.has_value()
                && count_type->layout->scalar_signed.value_or(false);
            if (signed_count) {
                auto *failed = BasicBlock::Create(context_, "shift.negative", current_function_);
                auto *ready = BasicBlock::Create(context_, "shift.ready", current_function_);
                builder_.CreateCondBr(builder_.CreateICmpSLT(right,
                                          ConstantInt::get(right->getType(), 0)),
                    failed, ready);
                builder_.SetInsertPoint(failed);
                builder_.CreateCall(module_.getFunction("ryo_panic_abort"));
                builder_.CreateUnreachable();
                builder_.SetInsertPoint(ready);
            }
            const auto bits = left->getType()->getIntegerBitWidth();
            auto *wide = builder_.CreateICmpUGE(right,
                ConstantInt::get(right->getType(), bits));
            auto *count = builder_.CreateIntCast(right, left->getType(), false);
            auto *safe_count = builder_.CreateSelect(wide,
                ConstantInt::get(left->getType(), 0), count);
            if (instruction.text == "<<") {
                result = builder_.CreateSelect(wide,
                    ConstantInt::get(left->getType(), 0),
                    builder_.CreateShl(left, safe_count));
            } else if (signed_integer) {
                result = builder_.CreateSelect(wide,
                    builder_.CreateAShr(left,
                        ConstantInt::get(left->getType(), bits - 1)),
                    builder_.CreateAShr(left, safe_count));
            } else {
                result = builder_.CreateSelect(wide,
                    ConstantInt::get(left->getType(), 0),
                    builder_.CreateLShr(left, safe_count));
            }
        }
        else if (instruction.text == "/" || instruction.text == "%") {
            auto *failed = BasicBlock::Create(context_, "divide.zero", current_function_);
            auto *ready = BasicBlock::Create(context_, "divide.ready", current_function_);
            builder_.CreateCondBr(builder_.CreateICmpEQ(right,
                                      ConstantInt::get(right->getType(), 0)),
                failed, ready);
            builder_.SetInsertPoint(failed);
            builder_.CreateCall(module_.getFunction("ryo_panic_abort"));
            builder_.CreateUnreachable();
            builder_.SetInsertPoint(ready);
            if (signed_integer) {
                auto *minimum = ConstantInt::get(context_,
                    APInt::getSignedMinValue(left->getType()->getIntegerBitWidth()));
                auto *overflow = builder_.CreateAnd(builder_.CreateICmpEQ(left, minimum),
                    builder_.CreateICmpEQ(right,
                        ConstantInt::getSigned(right->getType(), -1)));
                auto *safe_divisor = builder_.CreateSelect(overflow,
                    ConstantInt::get(right->getType(), 1), right);
                auto *ordinary = instruction.text == "/"
                    ? builder_.CreateSDiv(left, safe_divisor)
                    : builder_.CreateSRem(left, safe_divisor);
                result = builder_.CreateSelect(overflow,
                    instruction.text == "/" ? left
                        : static_cast<Value *>(ConstantInt::get(left->getType(), 0)),
                    ordinary);
            } else {
                result = instruction.text == "/"
                    ? builder_.CreateUDiv(left, right)
                    : builder_.CreateURem(left, right);
            }
        }
        else if (instruction.text == "==")
            result = builder_.CreateICmpEQ(left, right);
        else if (instruction.text == "!=")
            result = builder_.CreateICmpNE(left, right);
        else if (instruction.text == "<")
            result = signed_integer ? builder_.CreateICmpSLT(left, right)
                                    : builder_.CreateICmpULT(left, right);
        else if (instruction.text == "<=")
            result = signed_integer ? builder_.CreateICmpSLE(left, right)
                                    : builder_.CreateICmpULE(left, right);
        else if (instruction.text == ">")
            result = signed_integer ? builder_.CreateICmpSGT(left, right)
                                    : builder_.CreateICmpUGT(left, right);
        else if (instruction.text == ">=")
            result = signed_integer ? builder_.CreateICmpSGE(left, right)
                                    : builder_.CreateICmpUGE(left, right);
    }
        if (result == nullptr)
            result = undef(argument_type(instruction.type));
        break;
    case MirOpcode::Unary:
        if (instruction.text == "-")
            result = builder_.CreateNeg(operand(0));
        else if (instruction.text == "!" || instruction.text == "~")
            result = builder_.CreateNot(operand(0));
        else
            result = operand(0);
        break;
    case MirOpcode::Convert:
        if (!instruction.operands.empty() && value_type_ids_.contains(instruction.operands[0])) {
            const auto source_type = value_type_ids_.at(instruction.operands[0]);
            const auto *source = semantic_type(source_type);
            auto *input = typed_value(instruction.operands[0], source_type);
            auto *target = argument_type(instruction.type);
            if (input->getType()->isIntegerTy() && target->isIntegerTy()) {
                result = builder_.CreateIntCast(input, target, source != nullptr
                    && source->layout.has_value()
                    && source->layout->scalar_signed.value_or(false));
            } else {
                result = coerce(input, target);
            }
        }
        break;
    case MirOpcode::SliceConstruct:
        if (instruction.operands.size() >= 2
            && value_type_ids_.contains(instruction.operands[0])
            && value_type_ids_.contains(instruction.operands[1])) {
            auto *slice = argument_type(instruction.type);
            auto *pointer = typed_value(instruction.operands[0],
                value_type_ids_.at(instruction.operands[0]));
            auto *length = typed_value(instruction.operands[1],
                value_type_ids_.at(instruction.operands[1]));
            Value *value = UndefValue::get(slice);
            value = builder_.CreateInsertValue(value,
                coerce(pointer, PointerType::getUnqual(context_)), { 0 });
            auto *length_type = cast<StructType>(slice)->getElementType(1);
            value = builder_.CreateInsertValue(value, coerce(length, length_type), { 1 });
            result = value;
        }
        break;
    case MirOpcode::Call:
        if (instruction.callee.has_value()) {
            const auto found = functions_.find(*instruction.callee);
            if (found != functions_.end()) {
                auto *callee = found->second;
                const auto &abi = function_abis_.at(*instruction.callee);
                auto *pointer = PointerType::getUnqual(context_);
                auto *null_pointer = ConstantPointerNull::get(pointer);
                std::vector<Value *> arguments {
                    builder_.CreateLoad(pointer, effect_context_slot_), null_pointer,
                    null_pointer, null_pointer, suspension_status_
                };
                if (const auto point = current_points_.find(instruction.id);
                    point != current_points_.end()) {
                    arguments[2] = continuation_functions_.at(current_mir_->id);
                    arguments[3] = continuation_site(*point->second);
                }
                AllocaInst *sret_slot = nullptr;
                if (abi.has_sret) {
                    sret_slot = create_alloca(sret_storage_type(abi.result),
                        abi.result.alignment, "sret.result");
                    arguments.insert(arguments.begin(), sret_slot);
                }
                for (std::size_t index = 0; index < instruction.operands.size(); ++index) {
                    if (index >= abi.parameters.size())
                        break;
                    const auto &parameter = abi.parameters[index];
                    auto *argument = typed_value(instruction.operands[index], parameter.type);
                    if (parameter.kind == ABIKind::ByVal) {
                        auto *temporary = create_alloca(storage_type(parameter.type),
                            parameter.alignment, "byval.argument");
                        builder_.CreateStore(coerce(argument, storage_type(parameter.type)), temporary);
                        arguments.push_back(temporary);
                    } else {
                        arguments.push_back(coerce(argument, parameter.llvm_type));
                    }
                }
                auto *call = builder_.CreateCall(callee, arguments);
                unsigned call_parameter_index = abi.has_sret ? 6 : 5;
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
                    }
                    ++call_parameter_index;
                }
                if (current_points_.contains(instruction.id)) {
                    auto *status_type = StructType::get(Type::getInt1Ty(context_), pointer);
                    auto *flag_field = builder_.CreateStructGEP(status_type,
                        suspension_status_, 0);
                    auto *suspended = builder_.CreateLoad(Type::getInt1Ty(context_), flag_field);
                    auto *unwind = BasicBlock::Create(context_, "effect.call.unwind",
                        current_function_);
                    auto *proceed = BasicBlock::Create(context_, "effect.call.proceed",
                        current_function_);
                    builder_.CreateCondBr(suspended, unwind, proceed);
                    builder_.SetInsertPoint(unwind);
                    propagate_suspension();
                    builder_.SetInsertPoint(proceed);
                }
                if (abi.has_sret && sret_slot != nullptr) {
                    result = builder_.CreateLoad(sret_storage_type(abi.result), sret_slot,
                        "sret.value");
                } else if (!call->getType()->isVoidTy()) {
                    result = call;
                }
            }
        }
        if (result == nullptr)
            result = undef(argument_type(instruction.type));
        break;
    case MirOpcode::HandleBegin:
        if (effect_context_slot_ != nullptr && effect_dispatch_context_type_ != nullptr) {
            const auto scope = instruction.handler_scope.value_or(instruction.id);
            auto *saved = saved_effect_contexts_.at(scope);
            builder_.CreateStore(builder_.CreateLoad(PointerType::getUnqual(context_),
                                          effect_context_slot_), saved);
            auto *context = active_effect_contexts_.at(scope);
            auto *old = builder_.CreateLoad(PointerType::getUnqual(context_),
                effect_context_slot_);
            auto *copy = BasicBlock::Create(context_, "effect.context.copy", current_function_);
            auto *clear = BasicBlock::Create(context_, "effect.context.clear", current_function_);
            auto *ready = BasicBlock::Create(context_, "effect.context.ready", current_function_);
            builder_.CreateCondBr(builder_.CreateICmpNE(old,
                ConstantPointerNull::get(PointerType::getUnqual(context_))), copy, clear);
            builder_.SetInsertPoint(copy);
            builder_.CreateMemCpy(context, Align(8), old, Align(8),
                module_.getDataLayout().getTypeAllocSize(effect_dispatch_context_type_));
            builder_.CreateBr(ready);
            builder_.SetInsertPoint(clear);
            builder_.CreateMemSet(context, builder_.getInt8(0),
                module_.getDataLayout().getTypeAllocSize(effect_dispatch_context_type_), Align(8));
            builder_.CreateBr(ready);
            builder_.SetInsertPoint(ready);
            builder_.CreateStore(context, effect_context_slot_);
            if (const auto found = handle_context_slots_.find(scope);
                found != handle_context_slots_.end())
                builder_.CreateStore(context, found->second);
            auto *handle_result = handle_results_.at(scope);

            for (const auto &binding : instruction.handler_bindings) {
                if (binding.entry >= instruction.operands.size())
                    continue;
                const auto provider_value = instruction.operands[binding.entry];
                if (!value_type_ids_.contains(provider_value))
                    continue;
                const auto provider_type = value_type_ids_.at(provider_value);
                auto *provider_storage = create_alloca(storage_type(provider_type),
                    module_.getDataLayout().getABITypeAlign(storage_type(provider_type)).value(),
                    "effect.handler.value");
                builder_.CreateStore(coerce(typed_value(provider_value, provider_type),
                    storage_type(provider_type)), provider_storage);
                for (const auto &operation : binding.operations) {
                    const auto slot = dispatch_slot(binding.effect_type, operation.name);
                    auto *wrapper = operation.native_implementation.has_value()
                        ? native_handler_wrapper(*operation.native_implementation,
                            binding.effect_type, operation.name)
                        : handler_wrapper(operation.function);
                    if (slot == std::numeric_limits<std::size_t>::max() || wrapper == nullptr)
                        continue;
                    auto *entry_pointer = builder_.CreateInBoundsGEP(effect_dispatch_context_type_,
                        context, { builder_.getInt32(0),
                            builder_.getInt32(static_cast<unsigned>(slot)) },
                        "effect.dispatch.entry");
                    auto *parent_entry = create_alloca(effect_dispatch_entry_type_,
                        module_.getDataLayout().getABITypeAlign(effect_dispatch_entry_type_).value(),
                        "effect.dispatch.parent");
                    builder_.CreateStore(builder_.CreateLoad(effect_dispatch_entry_type_,
                        entry_pointer), parent_entry);
                    auto *receiver_field = builder_.CreateStructGEP(effect_dispatch_entry_type_,
                        entry_pointer, 0, "effect.dispatch.receiver");
                    auto *operation_field = builder_.CreateStructGEP(effect_dispatch_entry_type_,
                        entry_pointer, 1, "effect.dispatch.operation");
                    auto *parent_field = builder_.CreateStructGEP(effect_dispatch_entry_type_,
                        entry_pointer, 2, "effect.dispatch.parent");
                    auto *scope_field = builder_.CreateStructGEP(effect_dispatch_entry_type_,
                        entry_pointer, 3, "effect.dispatch.scope");
                    auto *result_field = builder_.CreateStructGEP(effect_dispatch_entry_type_,
                        entry_pointer, 4, "effect.dispatch.result");
                    auto *result_size_field = builder_.CreateStructGEP(effect_dispatch_entry_type_,
                        entry_pointer, 5, "effect.dispatch.result.size");
                    builder_.CreateStore(provider_storage, receiver_field);
                    builder_.CreateStore(wrapper, operation_field);
                    builder_.CreateStore(parent_entry, parent_field);
                    builder_.CreateStore(context, scope_field);
                    builder_.CreateStore(handle_result, result_field);
                    builder_.CreateStore(builder_.getInt64(
                        module_.getDataLayout().getTypeAllocSize(
                            argument_type(instruction.type)).getFixedValue()),
                        result_size_field);
                }
            }
        }
        break;
    case MirOpcode::HandleEnd:
        if (lowering_continuation_) {
            const auto scope = instruction.handler_scope.value_or(instruction.id);
            auto *context = builder_.CreateLoad(PointerType::getUnqual(context_),
                handle_context_slots_.at(scope));
            auto *matches = builder_.CreateICmpEQ(context,
                current_function_->getArg(3));
            auto *complete = BasicBlock::Create(context_, "continuation.handle.complete",
                current_function_);
            auto *proceed = BasicBlock::Create(context_, "continuation.handle.proceed",
                current_function_);
            builder_.CreateCondBr(matches, complete, proceed);
            builder_.SetInsertPoint(complete);
            auto *body_type = argument_type(instruction.type);
            auto *body_value = instruction.operands.empty()
                ? undef(body_type) : typed_value(instruction.operands.front(), instruction.type);
            auto *status_type = StructType::get(Type::getInt1Ty(context_),
                PointerType::getUnqual(context_));
            auto *flag_field = builder_.CreateStructGEP(status_type, suspension_status_, 0);
            auto *suspended = builder_.CreateLoad(Type::getInt1Ty(context_), flag_field);
            auto *use_handler = BasicBlock::Create(context_, "continuation.handle.handler",
                current_function_);
            auto *use_body = BasicBlock::Create(context_, "continuation.handle.body",
                current_function_);
            builder_.CreateCondBr(suspended, use_handler, use_body);
            builder_.SetInsertPoint(use_handler);
            builder_.CreateStore(builder_.CreateLoad(body_type, handle_results_.at(scope)),
                current_function_->getArg(2));
            builder_.CreateStore(builder_.getFalse(), flag_field);
            builder_.CreateRetVoid();
            builder_.SetInsertPoint(use_body);
            builder_.CreateStore(coerce(body_value, body_type), current_function_->getArg(2));
            builder_.CreateRetVoid();
            builder_.SetInsertPoint(proceed);
        }
        if (effect_context_slot_ != nullptr && !lowering_continuation_) {
            const auto scope = instruction.handler_scope.value_or(instruction.id);
            if (const auto found = saved_effect_contexts_.find(scope);
                found != saved_effect_contexts_.end()) {
                builder_.CreateStore(builder_.CreateLoad(PointerType::getUnqual(context_),
                    found->second), effect_context_slot_);
            }
        }
        if (!instruction.operands.empty()) {
            if (!lowering_continuation_ && suspension_status_ != nullptr
                && handle_results_.contains(instruction.handler_scope.value_or(instruction.id))
                && handle_context_slots_.contains(instruction.handler_scope.value_or(instruction.id))) {
                const auto scope = instruction.handler_scope.value_or(instruction.id);
                auto *status_type = StructType::get(Type::getInt1Ty(context_),
                    PointerType::getUnqual(context_));
                auto *flag_field = builder_.CreateStructGEP(status_type,
                    suspension_status_, 0);
                auto *scope_field = builder_.CreateStructGEP(status_type,
                    suspension_status_, 1);
                auto *suspended = builder_.CreateLoad(Type::getInt1Ty(context_), flag_field);
                auto *target = builder_.CreateLoad(PointerType::getUnqual(context_), scope_field);
                auto *matching = builder_.CreateAnd(suspended,
                    builder_.CreateICmpEQ(target, builder_.CreateLoad(
                        PointerType::getUnqual(context_), handle_context_slots_.at(scope))));
                auto *use_handler = BasicBlock::Create(context_, "effect.handle.return",
                    current_function_);
                auto *use_body = BasicBlock::Create(context_, "effect.handle.body",
                    current_function_);
                auto *join = BasicBlock::Create(context_, "effect.handle.join",
                    current_function_);
                builder_.CreateCondBr(matching, use_handler, use_body);
                builder_.SetInsertPoint(use_handler);
                auto *handler_value = builder_.CreateLoad(argument_type(instruction.type),
                    handle_results_.at(scope));
                builder_.CreateStore(builder_.getFalse(), flag_field);
                builder_.CreateBr(join);
                builder_.SetInsertPoint(use_body);
                auto *body_value = value_slots_.contains(instruction.operands.front())
                    ? builder_.CreateLoad(argument_type(instruction.type),
                        value_slots_.at(instruction.operands.front()))
                    : typed_value(instruction.operands.front(), instruction.type);
                builder_.CreateBr(join);
                builder_.SetInsertPoint(join);
                auto *merged = builder_.CreatePHI(argument_type(instruction.type), 2);
                merged->addIncoming(handler_value, use_handler);
                merged->addIncoming(body_value, use_body);
                result = merged;
            } else {
                result = typed_value(instruction.operands.front(), instruction.type);
            }
        }
        if (result == nullptr)
            result = undef(argument_type(instruction.type));
        break;
    case MirOpcode::Perform:
        if (!instruction.effect_type.has_value() || !instruction.effect_operation.has_value()
            || effect_context_slot_ == nullptr || effect_dispatch_context_type_ == nullptr) {
            result = undef(argument_type(instruction.type));
            break;
        }
        {
            const auto slot = dispatch_slot(*instruction.effect_type, *instruction.effect_operation);
            if (slot == std::numeric_limits<std::size_t>::max()) {
                result = undef(argument_type(instruction.type));
                break;
            }
            auto *context = builder_.CreateLoad(PointerType::getUnqual(context_),
                effect_context_slot_);
            auto *missing = BasicBlock::Create(context_, "effect.missing", current_function_);
            auto *invoke = BasicBlock::Create(context_, "effect.invoke", current_function_);
            auto *resume = BasicBlock::Create(context_, "effect.resume", current_function_);
            builder_.CreateCondBr(builder_.CreateICmpEQ(context,
                ConstantPointerNull::get(PointerType::getUnqual(context_))), missing, invoke);
            builder_.SetInsertPoint(missing);
            builder_.CreateCall(module_.getFunction("ryo_panic_abort"));
            builder_.CreateUnreachable();
            builder_.SetInsertPoint(invoke);
            auto *entry_pointer = builder_.CreateInBoundsGEP(effect_dispatch_context_type_,
                context, { builder_.getInt32(0), builder_.getInt32(static_cast<unsigned>(slot)) },
                "effect.dispatch.entry");
            auto *receiver_field = builder_.CreateStructGEP(effect_dispatch_entry_type_,
                entry_pointer, 0, "effect.dispatch.receiver");
            auto *scope_field = builder_.CreateStructGEP(effect_dispatch_entry_type_,
                entry_pointer, 3, "effect.dispatch.scope");
            auto *handler_result_field = builder_.CreateStructGEP(effect_dispatch_entry_type_,
                entry_pointer, 4, "effect.dispatch.result");
            auto *result_size_field = builder_.CreateStructGEP(effect_dispatch_entry_type_,
                entry_pointer, 5, "effect.dispatch.result.size");
            auto *receiver = builder_.CreateLoad(PointerType::getUnqual(context_), receiver_field);
            auto *scope = builder_.CreateLoad(PointerType::getUnqual(context_), scope_field);
            auto *handler_result = builder_.CreateLoad(PointerType::getUnqual(context_),
                handler_result_field);
            auto *handler_result_size = builder_.CreateLoad(Type::getInt64Ty(context_),
                result_size_field);
            auto *available = BasicBlock::Create(context_, "effect.available", current_function_);
            Function *static_wrapper = nullptr;
            if (instruction.static_native_implementation.has_value())
                static_wrapper = native_handler_wrapper(*instruction.static_native_implementation,
                    *instruction.effect_type, *instruction.effect_operation);
            else if (instruction.static_handler.has_value())
                static_wrapper = handler_wrapper(*instruction.static_handler);
            Value *operation = nullptr;
            if (static_wrapper == nullptr) {
                auto *operation_field = builder_.CreateStructGEP(effect_dispatch_entry_type_,
                    entry_pointer, 1, "effect.dispatch.operation");
                operation = builder_.CreateLoad(PointerType::getUnqual(context_), operation_field);
                builder_.CreateCondBr(builder_.CreateICmpEQ(operation,
                    ConstantPointerNull::get(PointerType::getUnqual(context_))), missing, available);
            } else {
                builder_.CreateBr(available);
            }
            builder_.SetInsertPoint(available);
            auto *operation_result_type = argument_type(instruction.type);
            auto *result_storage = create_alloca(operation_result_type,
                module_.getDataLayout().getABITypeAlign(operation_result_type).value(),
                "effect.result");
            auto *masked_context = create_alloca(effect_dispatch_context_type_, 8,
                "effect.context.masked");
            builder_.CreateMemCpy(masked_context, Align(8), context, Align(8),
                module_.getDataLayout().getTypeAllocSize(effect_dispatch_context_type_));
            auto *masked_entry = builder_.CreateInBoundsGEP(effect_dispatch_context_type_,
                masked_context, { builder_.getInt32(0), builder_.getInt32(static_cast<unsigned>(slot)) });
            auto *parent_field = builder_.CreateStructGEP(effect_dispatch_entry_type_,
                masked_entry, 2);
            auto *parent_entry = builder_.CreateLoad(PointerType::getUnqual(context_),
                parent_field);
            builder_.CreateStore(builder_.CreateLoad(effect_dispatch_entry_type_,
                parent_entry), masked_entry);
            const auto argument_count = instruction.operands.size();
            auto *argv_type = ArrayType::get(PointerType::getUnqual(context_),
                static_cast<unsigned>(std::max<std::size_t>(1, argument_count)));
            auto *argv = create_alloca(argv_type, 8, "effect.arguments");
            for (std::size_t index = 0; index < argument_count; ++index) {
                const auto value_id = instruction.operands[index];
                const auto type_id = value_type_ids_.contains(value_id)
                    ? value_type_ids_.at(value_id) : instruction.type;
                auto *argument_storage = create_alloca(storage_type(type_id),
                    module_.getDataLayout().getABITypeAlign(storage_type(type_id)).value(),
                    "effect.argument");
                builder_.CreateStore(coerce(typed_value(value_id, type_id), storage_type(type_id)),
                    argument_storage);
                auto *argument_pointer = builder_.CreateInBoundsGEP(argv_type, argv,
                    { builder_.getInt32(0), builder_.getInt32(static_cast<unsigned>(index)) });
                builder_.CreateStore(argument_storage, argument_pointer);
            }
            auto *invocation_type = ArrayType::get(PointerType::getUnqual(context_), 6);
            auto *invocation = create_alloca(invocation_type, 8, "effect.invocation");
            const auto store_invocation = [&](unsigned index, Value *item) {
                auto *field = builder_.CreateInBoundsGEP(invocation_type, invocation,
                    { builder_.getInt32(0), builder_.getInt32(index) });
                builder_.CreateStore(item, field);
            };
            const auto point = current_points_.find(instruction.id);
            if (point == current_points_.end()) {
                builder_.CreateCall(module_.getFunction("ryo_panic_abort"));
                builder_.CreateUnreachable();
                builder_.SetInsertPoint(resume);
                break;
            }
            store_invocation(0, continuation_functions_.at(current_mir_->id));
            store_invocation(1, continuation_site(*point->second));
            store_invocation(2, scope);
            store_invocation(3, result_storage);
            store_invocation(4, handler_result);
            store_invocation(5, suspension_status_);
            auto *wrapper_type = FunctionType::get(Type::getVoidTy(context_),
                { PointerType::getUnqual(context_), PointerType::getUnqual(context_),
                    PointerType::getUnqual(context_), PointerType::getUnqual(context_) }, false);
            if (static_wrapper != nullptr)
                builder_.CreateCall(static_wrapper,
                    { receiver, argv, invocation, masked_context });
            else
                builder_.CreateCall(wrapper_type, operation,
                    { receiver, argv, invocation, masked_context });
            auto *suspend = BasicBlock::Create(context_, "effect.suspend", current_function_);
            builder_.CreateBr(suspend);
            builder_.SetInsertPoint(suspend);
            if (lowering_continuation_) {
                auto *same_scope = builder_.CreateICmpEQ(scope,
                    current_function_->getArg(3));
                auto *replace = BasicBlock::Create(context_, "effect.replace.continuation",
                    current_function_);
                auto *forward = BasicBlock::Create(context_, "effect.forward.suspension",
                    current_function_);
                builder_.CreateCondBr(same_scope, replace, forward);
                builder_.SetInsertPoint(replace);
                builder_.CreateMemCpy(current_function_->getArg(2), Align(1),
                    handler_result, Align(1), handler_result_size);
                builder_.CreateRetVoid();
                builder_.SetInsertPoint(forward);
            }
            auto *status_type = StructType::get(Type::getInt1Ty(context_),
                PointerType::getUnqual(context_));
            builder_.CreateStore(builder_.getTrue(),
                builder_.CreateStructGEP(status_type, suspension_status_, 0));
            builder_.CreateStore(scope,
                builder_.CreateStructGEP(status_type, suspension_status_, 1));
            propagate_suspension();
            builder_.SetInsertPoint(resume);
            if (!value_type(instruction.type)->isVoidTy())
                result = builder_.CreateLoad(argument_type(instruction.type), result_storage,
                    "effect.result.value");
            else
                result = nullptr;
        }
        break;
    case MirOpcode::Resume:
        if (current_mir_ == nullptr || !current_mir_->is_handler) {
            result = undef(argument_type(instruction.type));
            break;
        }
        {
            auto *pointer = PointerType::getUnqual(context_);
            auto *invocation_type = ArrayType::get(pointer, 6);
            Value *invocation = current_function_->getArg(
                function_abis_.at(current_mir_->id).has_sret ? 2 : 1);
            if (lowering_continuation_) {
                auto *frame_type = continuation_frame_types_.at(current_mir_->id);
                auto *field = builder_.CreateInBoundsGEP(frame_type, continuation_frame_,
                    { builder_.getInt32(0), builder_.getInt32(4) });
                invocation = builder_.CreateLoad(pointer, field);
            }
            const auto load_invocation = [&](unsigned index) -> Value * {
                auto *field = builder_.CreateInBoundsGEP(invocation_type, invocation,
                    { builder_.getInt32(0), builder_.getInt32(index) });
                return builder_.CreateLoad(pointer, field);
            };
            auto *operation_result = load_invocation(3);
            if (!instruction.operands.empty()) {
                const auto operand_id = instruction.operands.front();
                const auto operand_type = value_type_ids_.contains(operand_id)
                    ? value_type_ids_.at(operand_id) : instruction.type;
                builder_.CreateStore(coerce(typed_value(operand_id, operand_type),
                    argument_type(operand_type)), operation_result);
            }
            auto *resume_type = argument_type(instruction.type);
            auto *resume_result = create_alloca(resume_type,
                module_.getDataLayout().getABITypeAlign(resume_type).value(),
                "effect.resume.result");
            auto *callback_type = FunctionType::get(Type::getVoidTy(context_),
                { pointer, pointer, pointer, pointer }, false);
            builder_.CreateCall(callback_type, load_invocation(0),
                { load_invocation(1), operation_result, resume_result,
                    load_invocation(2) });
            result = builder_.CreateLoad(resume_type, resume_result);
        }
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
    case MirOpcode::ConstructStruct:
    case MirOpcode::ConstructEnum: {
        if (instruction.opcode == MirOpcode::ConstructStruct) {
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
                }
            }
            known_enum_variants_[result] = tag;
        }
        if (instruction.opcode == MirOpcode::ConstructEnum) {
            result = builder_.CreateLoad(storage_type(instruction.type), object, "enum.value");
        }
        break;
    }
    case MirOpcode::Initialize:
    case MirOpcode::Assign:
    case MirOpcode::WriteField:
    case MirOpcode::PointerWrite:
        if (instruction.opcode == MirOpcode::PointerWrite && !instruction.operands.empty()) {
            auto *target = typed_value(instruction.operands.front(), instruction.type);
            auto *stored = instruction.operands.size() > 1
                ? typed_value(instruction.operands.back(), instruction.type)
                : nullptr;
            if (target != nullptr && stored != nullptr)
                builder_.CreateStore(stored, target);
        } else if (instruction.destination.has_value() && !instruction.operands.empty()) {
            const auto &destination_slot = current_mir_->slots[instruction.destination.value()];
            if (is_zero_sized(destination_slot.type))
                break;
            auto *pointer = destination_slot.projections.empty()
                ? static_cast<Value *>(slot_pointer(instruction.destination.value()))
                : slot_address(instruction.destination.value());
            if (pointer != nullptr) {
                auto *stored = typed_value(instruction.operands.back(),
                    destination_slot.type);
                stored = coerce(stored, slot_value_type(destination_slot));
                builder_.CreateStore(stored, pointer);
            }
        }
        break;
    case MirOpcode::ReadField:
        if (!instruction.slots.empty())
            result = instruction.opcode == MirOpcode::ReadField
                ? slot_address(instruction.slots.front())
                : slot_value(instruction.slots.front(), instruction.type);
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
        && instruction.opcode != MirOpcode::PointerWrite
        ) {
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

BasicBlock *LlvmBackend::continuation_edge(const MirEdge &edge)
{
    auto *target = blocks_.at(edge.target);
    if (edge.arguments.empty())
        return target;
    auto *transfer = BasicBlock::Create(context_, "continuation.edge", current_function_);
    auto saved = builder_.saveIP();
    builder_.SetInsertPoint(transfer);
    const auto block = std::find_if(current_mir_->blocks.begin(), current_mir_->blocks.end(),
        [&](const MirBlock &candidate) { return candidate.id == edge.target; });
    if (block != current_mir_->blocks.end()) {
        for (std::size_t i = 0; i < edge.arguments.size()
            && i < block->parameters.size(); ++i) {
            const auto &parameter = block->parameters[i];
            auto *incoming = value(edge.arguments[i], parameter.type);
            if (lowering_continuation_)
                builder_.CreateStore(incoming, value_slots_.at(parameter.value));
            else {
                values_[parameter.value] = incoming;
                value_type_ids_[parameter.value] = parameter.type;
            }
        }
    }
    builder_.CreateBr(target);
    builder_.restoreIP(saved);
    return transfer;
}

void LlvmBackend::lower_terminator(const MirTerminator &terminator)
{
    switch (terminator.kind) {
    case MirTerminatorKind::Return:
        if (lowering_continuation_) {
            auto *pointer = PointerType::getUnqual(context_);
            auto *frame_type = continuation_frame_types_.at(current_mir_->id);
            const auto load_parent = [&](unsigned index) -> Value * {
                auto *field = builder_.CreateInBoundsGEP(frame_type, continuation_frame_,
                    { builder_.getInt32(0), builder_.getInt32(index) });
                return builder_.CreateLoad(pointer, field);
            };
            auto *returned_type = argument_type(current_mir_->return_type);
            auto *returned = create_alloca(returned_type,
                module_.getDataLayout().getABITypeAlign(returned_type).value(),
                "continuation.return");
            if (!terminator.operands.empty())
                builder_.CreateStore(coerce(value(terminator.operands.front(),
                    current_mir_->return_type), returned_type), returned);
            else
                builder_.CreateStore(undef(returned_type), returned);
            auto *parent = load_parent(1);
            auto *has_parent = builder_.CreateICmpNE(parent,
                ConstantPointerNull::get(pointer));
            auto *forward = BasicBlock::Create(context_, "continuation.forward",
                current_function_);
            auto *finish = BasicBlock::Create(context_, "continuation.finish",
                current_function_);
            builder_.CreateCondBr(has_parent, forward, finish);
            builder_.SetInsertPoint(forward);
            auto *callback_type = FunctionType::get(Type::getVoidTy(context_),
                { pointer, pointer, pointer, pointer }, false);
            builder_.CreateCall(callback_type, parent,
                { load_parent(2), returned, current_function_->getArg(2),
                    current_function_->getArg(3) });
            builder_.CreateRetVoid();
            builder_.SetInsertPoint(finish);
            if (current_mir_->is_handler) {
                auto *invocation = load_parent(4);
                auto *invocation_type = ArrayType::get(pointer, 6);
                auto *handler_result_field = builder_.CreateInBoundsGEP(invocation_type,
                    invocation, { builder_.getInt32(0), builder_.getInt32(4) });
                auto *handler_result = builder_.CreateLoad(pointer, handler_result_field);
                builder_.CreateMemCpy(handler_result,
                    module_.getDataLayout().getABITypeAlign(returned_type), returned,
                    module_.getDataLayout().getABITypeAlign(returned_type),
                    module_.getDataLayout().getTypeAllocSize(returned_type));
            }
            builder_.CreateMemCpy(current_function_->getArg(2),
                module_.getDataLayout().getABITypeAlign(returned_type),
                returned, module_.getDataLayout().getABITypeAlign(returned_type),
                module_.getDataLayout().getTypeAllocSize(returned_type));
            builder_.CreateRetVoid();
            break;
        }
        if (current_sret_ != nullptr) {
            if (!terminator.operands.empty()) {
                auto *returned = value(terminator.operands.front(), current_mir_->return_type);
                builder_.CreateStore(coerce(returned, sret_storage_type(function_abis_.at(current_mir_->id).result)), current_sret_);
            }
            end_alloca_lifetimes();
            builder_.CreateRetVoid();
        } else if (current_function_->getReturnType()->isVoidTy() || terminator.operands.empty()) {
            end_alloca_lifetimes();
            builder_.CreateRetVoid();
        } else {
            auto *returned = value(terminator.operands.front(), current_mir_->return_type);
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
            true_target = continuation_edge(terminator.successors[0]);
            false_target = continuation_edge(terminator.successors[1]);
            builder_.CreateCondBr(condition, true_target, false_target);
        } else
            builder_.CreateUnreachable();
        break;
    case MirTerminatorKind::Branch:
        if (!terminator.successors.empty()) {
            const auto &edge = terminator.successors.front();
            builder_.CreateBr(continuation_edge(edge));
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
                builder_.CreateBr(continuation_edge(*matching));
                break;
            }
            auto *tag = enum_tag(enum_type, object);
            auto *switch_inst = builder_.CreateSwitch(tag,
                continuation_edge(terminator.successors.front()),
                static_cast<unsigned>(terminator.successors.size()));
            for (const auto &edge : terminator.successors) {
                const auto index = variant_index(enum_type, edge.variant.value_or(0));
                if (!index.has_value())
                    continue;
                auto *target = continuation_edge(edge);
                switch_inst->addCase(ConstantInt::get(Type::getInt32Ty(context_), *index), target);
            }
        }
        break;
    case MirTerminatorKind::Panic:
    case MirTerminatorKind::Abort:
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
    const auto hidden_offset = function_abis_.at(function.id).has_sret ? 1U : 0U;
    suspension_status_ = current_function_->getArg(4 + hidden_offset);
    lowering_continuation_ = false;
    current_sret_ = nullptr;
    values_.clear();
    value_slots_.clear();
    value_type_ids_.clear();
    slots_.clear();
    known_enum_variants_.clear();
    lifetimed_allocas_.clear();
    blocks_.clear();
    current_points_.clear();
    handle_frame_indices_.clear();
    handle_end_blocks_.clear();
    handle_results_.clear();
    handle_context_slots_.clear();
    for (const auto &point : function.continuation_points)
        current_points_.emplace(point.instruction, &point);
    std::size_t handle_index = 0;
    for (const auto &block : function.blocks)
        for (const auto &instruction : block.instructions) {
            if (instruction.opcode == MirOpcode::HandleBegin)
                handle_frame_indices_.emplace(instruction.handler_scope.value_or(instruction.id),
                    handle_index++);
            if (instruction.opcode == MirOpcode::HandleEnd)
                handle_end_blocks_.emplace(instruction.handler_scope.value_or(instruction.id),
                    block.id);
        }
    saved_effect_contexts_.clear();
    active_effect_contexts_.clear();
    for (const auto &block : function.blocks) {
        blocks_[block.id] = BasicBlock::Create(context_, "bb" + std::to_string(block.id), current_function_);
    }
    create_slots(function);
    builder_.SetInsertPoint(&current_function_->getEntryBlock());
    effect_context_slot_ = create_alloca(PointerType::getUnqual(context_),
        module_.getDataLayout().getABITypeAlign(PointerType::getUnqual(context_)).value(),
        "effect.context.parameter");
    auto *handle_pointer = PointerType::getUnqual(context_);
    for (const auto &block : function.blocks)
        for (const auto &instruction : block.instructions)
            if (instruction.opcode == MirOpcode::HandleBegin) {
                const auto scope = instruction.handler_scope.value_or(instruction.id);
                auto *context = create_alloca(effect_dispatch_context_type_,
                    module_.getDataLayout().getABITypeAlign(effect_dispatch_entry_type_).value(),
                    "effect.context");
                auto *saved = create_alloca(handle_pointer,
                    module_.getDataLayout().getABITypeAlign(handle_pointer).value(),
                    "effect.context.previous");
                auto *result_type = argument_type(instruction.type);
                auto *handle_result = create_alloca(result_type,
                    module_.getDataLayout().getABITypeAlign(result_type).value(),
                    "effect.handle.result");
                auto *context_slot = create_alloca(handle_pointer,
                    module_.getDataLayout().getABITypeAlign(handle_pointer).value(),
                    "effect.handle.context.slot");
                builder_.CreateStore(ConstantPointerNull::get(handle_pointer), context_slot);
                active_effect_contexts_.emplace(scope, context);
                saved_effect_contexts_.emplace(scope, saved);
                handle_results_.emplace(scope, handle_result);
                handle_context_slots_.emplace(scope, context_slot);
            }
    if (function.has_continuation) {
        auto *pointer = PointerType::getUnqual(context_);
        auto *frame_type = continuation_frame_types_.at(function.id);
        continuation_frame_ = create_alloca(frame_type,
            module_.getDataLayout().getABITypeAlign(pointer).value(),
            "continuation.frame");
        const auto save_pointer = [&](std::size_t index, Value *pointer_value) {
            auto *field = builder_.CreateInBoundsGEP(frame_type, continuation_frame_,
                { builder_.getInt32(0), builder_.getInt32(static_cast<unsigned>(index)) });
            builder_.CreateStore(pointer_value, field);
        };
        save_pointer(0, effect_context_slot_);
        save_pointer(1, current_function_->getArg(2 + hidden_offset));
        save_pointer(2, current_function_->getArg(3 + hidden_offset));
        save_pointer(3, suspension_status_);
        save_pointer(4, current_function_->getArg(1 + hidden_offset));
        for (const auto &slot : function.slots)
            save_pointer(5 + slot.id, slots_.at(slot.id));
        std::unordered_map<ValueId, TypeId> result_types;
        for (const auto &block : function.blocks) {
            for (const auto &parameter : block.parameters) {
                result_types.emplace(parameter.value, parameter.type);
            }
            for (const auto &instruction : block.instructions)
                if (instruction.result.has_value()) {
                    result_types.emplace(*instruction.result, instruction.type);
                }
        }
        const auto &live_values = continuation_frame_values_.at(function.id);
        for (const auto &[id, type] : result_types) {
            auto *value_type = argument_type(type);
            auto *slot = create_alloca(value_type,
                module_.getDataLayout().getABITypeAlign(value_type).value(),
                "continuation.value." + std::to_string(id));
            value_slots_.emplace(id, slot);
            value_type_ids_.emplace(id, type);
            const auto found = std::lower_bound(live_values.begin(), live_values.end(), id);
            if (found != live_values.end() && *found == id)
                save_pointer(5 + function.slots.size()
                    + static_cast<std::size_t>(found - live_values.begin()), slot);
        }
        const auto handle_base = 5 + function.slots.size() + live_values.size();
        for (const auto &[scope, index] : handle_frame_indices_) {
            save_pointer(handle_base + 4 * index, active_effect_contexts_.at(scope));
            save_pointer(handle_base + 4 * index + 1, saved_effect_contexts_.at(scope));
            save_pointer(handle_base + 4 * index + 2, handle_results_.at(scope));
            save_pointer(handle_base + 4 * index + 3, handle_context_slots_.at(scope));
        }
    } else {
        continuation_frame_ = nullptr;
    }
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
        for (const auto &parameter : block.parameters)
            if (const auto found = value_slots_.find(parameter.value);
                found != value_slots_.end())
                builder_.CreateStore(values_.at(parameter.value), found->second);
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
    effect_context_slot_ = nullptr;
    continuation_frame_ = nullptr;
    suspension_status_ = nullptr;
}

void LlvmBackend::lower_continuation(const MirFunction &function)
{
    auto *callback = continuation_functions_.at(function.id);
    current_mir_ = &function;
    current_function_ = callback;
    current_sret_ = nullptr;
    lowering_continuation_ = true;
    values_.clear();
    value_slots_.clear();
    value_type_ids_.clear();
    slots_.clear();
    blocks_.clear();
    saved_effect_contexts_.clear();
    active_effect_contexts_.clear();
    current_points_.clear();
    handle_frame_indices_.clear();
    handle_end_blocks_.clear();
    handle_results_.clear();
    handle_context_slots_.clear();
    std::size_t handle_index = 0;
    for (const auto &block : function.blocks)
        for (const auto &instruction : block.instructions) {
            if (instruction.opcode == MirOpcode::HandleBegin)
                handle_frame_indices_.emplace(instruction.handler_scope.value_or(instruction.id),
                    handle_index++);
            if (instruction.opcode == MirOpcode::HandleEnd)
                handle_end_blocks_.emplace(instruction.handler_scope.value_or(instruction.id),
                    block.id);
        }
    for (const auto &point : function.continuation_points)
        current_points_.emplace(point.instruction, &point);
    auto *entry = BasicBlock::Create(context_, "entry", callback);
    builder_.SetInsertPoint(entry);
    auto *pointer = PointerType::getUnqual(context_);
    auto *site_type = ArrayType::get(pointer, 2);
    auto *frame_field = builder_.CreateInBoundsGEP(site_type, callback->getArg(0),
        { builder_.getInt32(0), builder_.getInt32(0) });
    continuation_frame_ = builder_.CreateLoad(pointer, frame_field);
    auto *frame_type = continuation_frame_types_.at(function.id);
    const auto load_frame = [&](std::size_t index) -> Value * {
        auto *field = builder_.CreateInBoundsGEP(frame_type, continuation_frame_,
            { builder_.getInt32(0), builder_.getInt32(static_cast<unsigned>(index)) });
        return builder_.CreateLoad(pointer, field);
    };
    effect_context_slot_ = load_frame(0);
    suspension_status_ = load_frame(3);
    for (const auto &slot : function.slots)
        slots_.emplace(slot.id, load_frame(5 + slot.id));
    for (const auto &block : function.blocks) {
        for (const auto &parameter : block.parameters) {
            value_type_ids_.emplace(parameter.value, parameter.type);
        }
        for (const auto &instruction : block.instructions)
            if (instruction.result.has_value()) {
                value_type_ids_.emplace(*instruction.result, instruction.type);
            }
    }
    const auto &live_values = continuation_frame_values_.at(function.id);
    for (const auto &[id, type] : value_type_ids_) {
        const auto found = std::lower_bound(live_values.begin(), live_values.end(), id);
        if (found != live_values.end() && *found == id) {
            value_slots_.emplace(id, load_frame(5 + function.slots.size()
                + static_cast<std::size_t>(found - live_values.begin())));
        } else {
            auto *value_type = argument_type(type);
            value_slots_.emplace(id, create_alloca(value_type,
                module_.getDataLayout().getABITypeAlign(value_type).value(),
                "continuation.local." + std::to_string(id)));
        }
    }
    const auto handle_base = 5 + function.slots.size() + live_values.size();
    for (const auto &[scope, index] : handle_frame_indices_) {
        active_effect_contexts_.emplace(scope, load_frame(handle_base + 4 * index));
        saved_effect_contexts_.emplace(scope, load_frame(handle_base + 4 * index + 1));
        handle_results_.emplace(scope, load_frame(handle_base + 4 * index + 2));
        handle_context_slots_.emplace(scope, load_frame(handle_base + 4 * index + 3));
    }
    for (const auto &block : function.blocks)
        blocks_.emplace(block.id, BasicBlock::Create(context_,
            "resume.bb" + std::to_string(block.id), callback));
    auto *state_field = builder_.CreateInBoundsGEP(site_type, callback->getArg(0),
        { builder_.getInt32(0), builder_.getInt32(1) });
    auto *state_pointer = builder_.CreateLoad(pointer, state_field);
    auto *state = builder_.CreatePtrToInt(state_pointer, Type::getInt32Ty(context_));
    auto *invalid = BasicBlock::Create(context_, "invalid", callback);
    auto *dispatch = builder_.CreateSwitch(state, invalid,
        static_cast<unsigned>(function.continuation_points.size()));
    builder_.SetInsertPoint(invalid);
    builder_.CreateUnreachable();
    for (const auto &point : function.continuation_points) {
        auto *start = BasicBlock::Create(context_, "resume.start", callback);
        dispatch->addCase(builder_.getInt32(point.resume_block), start);
        builder_.SetInsertPoint(start);
        for (const auto &block : function.blocks)
            for (const auto &instruction : block.instructions)
                if (instruction.id == point.instruction && instruction.result.has_value()) {
                    auto *destination = value_slots_.at(*instruction.result);
                    auto *type = argument_type(instruction.type);
                    builder_.CreateStore(builder_.CreateLoad(type, callback->getArg(1)),
                        destination);
                }
        builder_.CreateBr(blocks_.at(point.resume_block));
    }
    for (const auto &block : function.blocks) {
        builder_.SetInsertPoint(blocks_.at(block.id));
        for (const auto &instruction : block.instructions)
            lower_instruction(instruction);
        if (block.terminator.has_value())
            lower_terminator(*block.terminator);
        else
            builder_.CreateUnreachable();
    }
    current_mir_ = nullptr;
    current_function_ = nullptr;
    effect_context_slot_ = nullptr;
    continuation_frame_ = nullptr;
    suspension_status_ = nullptr;
    lowering_continuation_ = false;
}

void LlvmBackend::propagate_suspension()
{
    auto *pointer = PointerType::getUnqual(context_);
    auto *status_type = StructType::get(Type::getInt1Ty(context_), pointer);
    auto *scope_field = builder_.CreateStructGEP(status_type, suspension_status_, 1);
    auto *target = builder_.CreateLoad(pointer, scope_field);
    for (const auto &[scope, block] : handle_end_blocks_) {
        const auto found = handle_context_slots_.find(scope);
        if (found == handle_context_slots_.end()) continue;
        auto *context = builder_.CreateLoad(pointer, found->second);
        auto *match = builder_.CreateAnd(builder_.CreateICmpNE(context,
            ConstantPointerNull::get(pointer)), builder_.CreateICmpEQ(target, context));
        auto *next = BasicBlock::Create(context_, "effect.unwind.next", current_function_);
        builder_.CreateCondBr(match, blocks_.at(block), next);
        builder_.SetInsertPoint(next);
    }
    if (lowering_continuation_ || current_sret_ != nullptr
        || current_function_->getReturnType()->isVoidTy()) {
        builder_.CreateRetVoid();
    } else {
        builder_.CreateRet(undef(current_function_->getReturnType()));
    }
}

Value *LlvmBackend::continuation_site(const MirContinuationPoint &point)
{
    auto *pointer = PointerType::getUnqual(context_);
    auto *site_type = ArrayType::get(pointer, 2);
    auto *site = create_alloca(site_type, module_.getDataLayout().getABITypeAlign(pointer).value(),
        "continuation.site");
    auto *frame = builder_.CreateInBoundsGEP(site_type, site,
        { builder_.getInt32(0), builder_.getInt32(0) });
    auto *state = builder_.CreateInBoundsGEP(site_type, site,
        { builder_.getInt32(0), builder_.getInt32(1) });
    builder_.CreateStore(continuation_frame_, frame);
    builder_.CreateStore(builder_.CreateIntToPtr(builder_.getInt32(point.resume_block), pointer),
        state);
    return site;
}

} // namespace ryo::compiler
