#include <ryo/compiler/limits.hpp>
#include <ryo/compiler/llvm_backend.hpp>
#include <ryo/compiler/storage_layout.hpp>

#include <llvm/ADT/APFloat.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/BinaryFormat/Dwarf.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/Linker/Linker.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MathExtras.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/ThreadPool.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/Transforms/IPO/AlwaysInliner.h>
#include <llvm/Transforms/IPO/Inliner.h>
#include <llvm/Transforms/IPO/StripDeadPrototypes.h>
#include <llvm/Transforms/Utils/Mem2Reg.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>
#include <llvm/Transforms/Utils/SplitModule.h>

#include <algorithm>
#include <cassert>
#include <cmath>
#include <limits>
#include <unordered_set>

namespace ryo::compiler {

static StructType *task_invocation_type(LLVMContext &context)
{
    auto *pointer = PointerType::getUnqual(context);
    std::vector<Type *> fields(10, pointer);
    fields.push_back(Type::getInt64Ty(context));
    fields.push_back(Type::getInt64Ty(context));
    fields.push_back(Type::getInt64Ty(context));
    return StructType::get(context, fields);
}

using namespace llvm;

namespace {

constexpr auto diagnostic_buffer_capacity = limits::llvm_diagnostic_buffer_capacity;

[[nodiscard]] CodeGenOptLevel codegen_opt_level(OptLevel level)
{
    switch (level) {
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
}

[[nodiscard]] OptimizationLevel optimization_level(OptLevel level)
{
    switch (level) {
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
}

struct ModulePassContext {
    PassBuilder passes;
    LoopAnalysisManager loops;
    FunctionAnalysisManager functions;
    CGSCCAnalysisManager call_graph;
    ModuleAnalysisManager modules;

    explicit ModulePassContext(TargetMachine &target)
        : passes(&target)
    {
        passes.registerLoopAnalyses(loops);
        passes.registerFunctionAnalyses(functions);
        passes.registerCGSCCAnalyses(call_graph);
        passes.registerModuleAnalyses(modules);
        passes.crossRegisterProxies(loops, functions, call_graph, modules);
    }
};

[[nodiscard]] std::optional<std::string> optimize_module(
    Module &module, TargetMachine &target_machine, OptLevel opt_level)
{
    std::string verification;
    raw_string_ostream diagnostics(verification);
    if (verifyModule(module, &diagnostics)) {
        diagnostics.flush();
        return "LLVM module verification failed: " + verification;
    }

    ModulePassContext context(target_machine);
    auto &passes = context.passes;
    auto &modules = context.modules;
    const auto level = optimization_level(opt_level);
    // Optimized pipelines already run SROA and mem2reg. Running the promotion
    // pass before them duplicates that work across the whole module. O0 still
    // needs the small promotion pass for storage-free values.
    if (level == OptimizationLevel::O0) {
        ModulePassManager representation;
        representation.addPass(createModuleToFunctionPassAdaptor(PromotePass()));
        representation.run(module, modules);
    }
    auto pipeline = level == OptimizationLevel::O0 ? passes.buildO0DefaultPipeline(level)
                                                   : passes.buildPerModuleDefaultPipeline(level);
    pipeline.run(module, modules);

    verification.clear();
    if (verifyModule(module, &diagnostics)) {
        diagnostics.flush();
        return "optimized LLVM module verification failed: " + verification;
    }
    return std::nullopt;
}

[[nodiscard]] std::unique_ptr<TargetMachine> create_target_machine(
    const Triple &triple, StringRef cpu, StringRef features, OptLevel level, std::string &error)
{
    const auto *target = TargetRegistry::lookupTarget(triple, error);
    if (target == nullptr) {
        error = "unknown LLVM target `" + triple.str() + "`: " + error;
        return nullptr;
    }
    // Linux toolchains may link PIE by default, including across codegen units.
    std::optional<Reloc::Model> relocation;
    if (triple.isOSLinux())
        relocation = Reloc::PIC_;
    auto machine = std::unique_ptr<TargetMachine>(target->createTargetMachine(triple, cpu, features,
        TargetOptions { }, relocation, std::nullopt, codegen_opt_level(level)));
    if (!machine)
        error = "LLVM cannot create target machine for `" + triple.str() + "`";
    return machine;
}

[[nodiscard]] std::string serialize_module(Module &module)
{
    SmallVector<char, 0> bytes;
    raw_svector_ostream output(bytes);
    WriteBitcodeToFile(module, output);
    return { bytes.begin(), bytes.end() };
}

[[nodiscard]] Expected<std::unique_ptr<Module>> parse_module(
    StringRef bitcode, LLVMContext &context)
{
    return parseBitcodeFile(MemoryBufferRef(bitcode, "ryo.codegen-unit"), context);
}

}

const std::optional<StorageLayout> &LlvmBackend::language_layout(TypeId id)
{
    const auto found = storage_layouts_.find(id);
    if (found != storage_layouts_.end())
        return found->second;
    return storage_layouts_.emplace(id, storage_layout(program_.types, id)).first->second;
}

LlvmBackend::LlvmBackend(const MirProgram &program, std::string requested_triple,
    OptLevel opt_level, bool check_unsafe, bool retain_module_text, unsigned codegen_units,
    bool single_object)
    : program_(program)
    , module_("ryo", context_)
    , builder_(context_)
    , opt_level_(opt_level)
    , check_unsafe_(check_unsafe)
    , retain_module_text_(retain_module_text)
    , codegen_units_(std::max(1U, codegen_units))
    , single_object_(single_object)
{
    const auto triple
        = requested_triple.empty() ? sys::getDefaultTargetTriple() : std::move(requested_triple);
    const Triple llvm_triple(triple);
    if (!llvm_triple.isMacOSX() && !llvm_triple.isOSWindows() && !llvm_triple.isOSLinux()) {
        result_.diagnostics.emplace_back(DiagnosticPhase::Backend,
            "unsupported target operating system in `" + triple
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
        target_abi_ = llvm_triple.isOSWindows() ? TargetABI::X86_64Windows : TargetABI::X86_64SysV;
        LLVMInitializeX86TargetInfo();
        LLVMInitializeX86Target();
        LLVMInitializeX86TargetMC();
        LLVMInitializeX86AsmPrinter();
        break;
    default:
        result_.diagnostics.emplace_back(DiagnosticPhase::Backend,
            "unsupported target architecture in `" + triple
                + "`; supported architectures are arm64 and x86-64");
        return;
    }
    // The default target is the current host.  Supplying the host CPU lets LLVM
    // select the matching scheduling model and instruction set instead of
    // falling back to the deliberately conservative generic model.  Keep
    // explicit cross targets generic because host features would be invalid for
    // those targets.
    const Triple host_triple(sys::getProcessTriple());
    const bool is_host_target = llvm_triple.getArch() == host_triple.getArch()
        && llvm_triple.getOS() == host_triple.getOS();
    auto cpu = StringRef("generic");
    if (is_host_target) {
        const auto host_cpu = sys::getHostCPUName();
        if (!host_cpu.empty())
            cpu = host_cpu;
    }
    target_cpu_ = cpu.str();
    std::string error;
    target_machine_
        = create_target_machine(llvm_triple, target_cpu_, target_features_, opt_level_, error);
    if (target_machine_ == nullptr) {
        result_.diagnostics.emplace_back(DiagnosticPhase::Backend, error);
        return;
    }
    // Local IR names are only observable in textual dumps. DWARF and
    // linkage names are independent of the local symbol table.
    context_.setDiscardValueNames(!retain_module_text_);
    module_.setTargetTriple(llvm_triple);
    module_.setDataLayout(target_machine_->createDataLayout());
    if (llvm_triple.isOSLinux())
        module_.setPICLevel(PICLevel::BigPIC);
}

LlvmBackendResult LlvmBackend::lower()
{
    if (target_machine_ == nullptr)
        return result_;
    if (program_.debug_info) {
        debug_builder_ = std::make_unique<DIBuilder>(module_);
        module_.addModuleFlag(Module::Warning, "Debug Info Version", DEBUG_METADATA_VERSION);
        if (module_.getTargetTriple().isOSWindows())
            module_.addModuleFlag(Module::Warning, "CodeView", 1);
        else
            module_.addModuleFlag(Module::Warning, "Dwarf Version", 4);
        const auto filename = program_.source_locations.empty()
            ? "ryo"
            : program_.source_locations.begin()->second.file;
        auto *file = debug_builder_->createFile(filename, program_.source_directory);
        debug_builder_->createCompileUnit(dwarf::DW_LANG_C, file, "Ryo", opt_level_ != OptLevel::O0,
            "", 0, "", DICompileUnit::LineTablesOnly);
    }
    initialize_effect_dispatch();
    declare_runtime();
    for (const auto &declaration : program_.declarations) {
        if (declaration.kind != MirDeclarationKind::Global)
            continue;
        auto *type = slot_value_type(MirSlot { .type = declaration.type });
        auto *global = new GlobalVariable(module_, type, false, GlobalValue::InternalLinkage,
            Constant::getNullValue(type),
            "ryo.global." + std::to_string(declaration.id) + "." + declaration.name);
        const auto natural_alignment = type->isVoidTy()
            ? std::uint64_t { 1 }
            : module_.getDataLayout().getABITypeAlign(type).value();
        const auto layout_alignment
            = language_layout(declaration.type)
                  .transform([](const StorageLayout &layout) { return layout.alignment; })
                  .value_or(std::uint64_t { 1 });
        const auto object_alignment = declaration.declared_alignment.value_or(
            std::max(natural_alignment, layout_alignment));
        global->setAlignment(Align(std::max<std::uint64_t>(1, object_alignment)));
        globals_.emplace(declaration.id, global);
    }
    for (const auto &function : program_.functions) {
        declare_function(function);
    }
    if (!result_.diagnostics.empty())
        return result_;
    for (const auto &function : program_.functions)
        if (function.export_symbol)
            declare_c_export(function);
    if (!result_.diagnostics.empty())
        return result_;
    for (const auto &function : program_.functions)
        if (function.has_continuation)
            declare_continuation(function);
    for (const auto &function : program_.functions) {
        lower_function(function);
    }
    for (const auto &function : program_.functions)
        if (function.has_continuation)
            lower_continuation(function);
    declare_global_initializer();
    declare_program_entry();
    instrument_source_traces();
    if (source_table_) {
        source_text_->replaceInitializer(
            ConstantDataArray::getString(context_, source_bytes_, false));
        source_table_->replaceInitializer(ConstantArray::get(
            ArrayType::get(diagnostic_metadata_type(), source_entries_.size()), source_entries_));
    }
    if (debug_builder_) {
        for (auto &function : module_)
            if (auto *scope = function.getSubprogram())
                for (auto &block : function)
                    for (auto &instruction : block)
                        if (!instruction.getDebugLoc())
                            instruction.setDebugLoc(DILocation::get(context_, 0, 0, scope));
        debug_builder_->finalize();
    }
    annotate_runtime_attributes();

    std::string verification;
    raw_string_ostream diagnostics(verification);
    if (verifyModule(module_, &diagnostics)) {
        diagnostics.flush();
        result_.diagnostics.emplace_back(
            DiagnosticPhase::Backend, "LLVM module verification failed: " + verification);
        return result_;
    }

    const auto definition_count = static_cast<unsigned>(std::ranges::count_if(
        module_, [](const Function &function) { return !function.isDeclaration(); }));
    const auto unit_count = std::min(codegen_units_, definition_count);
    if (!retain_module_text_ && unit_count > 1) {
        // SplitModule can separate callers from their callees. Honor explicit
        // always-inline requests while all definitions are still visible.
        const bool has_always_inline = std::ranges::any_of(module_, [](const Function &function) {
            return function.hasFnAttribute(Attribute::AlwaysInline);
        });
        if (has_always_inline || opt_level_ != OptLevel::O0) {
            ModulePassContext context(*target_machine_);
            if (has_always_inline)
                AlwaysInlinerPass().run(module_, context.modules);
            if (opt_level_ != OptLevel::O0) {
                auto inliner = context.passes.buildInlinerPipeline(
                    optimization_level(opt_level_), ThinOrFullLTOPhase::None);
                inliner.run(module_, context.modules);
            }
        }

        // Only serialized bitcode crosses the context boundary. Keep results
        // in partition order even when workers finish in a different order.
        std::vector<std::string> optimized;
        if (single_object_)
            optimized.resize(unit_count);
        else
            object_buffers_.resize(unit_count);
        std::vector<std::string> unit_errors(unit_count);
        const Triple target_triple(module_.getTargetTriple());
        const auto process = [&](unsigned index, StringRef bitcode) {
            LLVMContext context;
            context.setDiscardValueNames(true);
            auto parsed = parse_module(bitcode, context);
            if (!parsed) {
                unit_errors[index]
                    = "cannot read split LLVM module: " + toString(parsed.takeError());
                return;
            }
            auto unit = std::move(*parsed);
            std::string target_error;
            auto target = create_target_machine(
                target_triple, target_cpu_, target_features_, opt_level_, target_error);
            if (!target) {
                unit_errors[index] = std::move(target_error);
                return;
            }
            if (const auto diagnostic = optimize_module(*unit, *target, opt_level_)) {
                unit_errors[index] = *diagnostic;
                return;
            }
            if (single_object_) {
                optimized[index] = serialize_module(*unit);
                return;
            }
            raw_svector_ostream output(object_buffers_[index]);
            legacy::PassManager passes;
            if (target->addPassesToEmitFile(passes, output, nullptr, CodeGenFileType::ObjectFile)) {
                unit_errors[index] = "LLVM target cannot emit an object file";
                return;
            }
            passes.run(*unit);
        };
        DefaultThreadPool workers;
        ModuleAnalysisManager analyses;
        unsigned next = 0;
        // Spread large bodies across units before the round-robin split.
        module_.getFunctionList().sort([](const Function &a, const Function &b) {
            return a.getInstructionCount() > b.getInstructionCount();
        });
        SplitModule(
            module_, unit_count,
            [&](std::unique_ptr<Module> partition) {
                // SplitModule clones declarations for every symbol into each unit.
                // Keep only the imports this unit needs before writing its bitcode.
                StripDeadPrototypesPass().run(*partition, analyses);
                workers.async([&, index = next++, bytes = serialize_module(*partition)] {
                    process(index, bytes);
                });
            },
            /*PreserveLocals=*/false, /*RoundRobin=*/true);
        workers.wait();
        for (std::size_t index = 0; index < unit_errors.size(); ++index) {
            if (!unit_errors[index].empty()) {
                result_.diagnostics.emplace_back(DiagnosticPhase::Backend,
                    "codegen unit " + std::to_string(index) + ": " + unit_errors[index]);
            }
        }
        if (!result_.diagnostics.empty())
            return result_;

        if (single_object_) {
            auto combined = std::make_unique<Module>("ryo", context_);
            combined->setTargetTriple(module_.getTargetTriple());
            combined->setDataLayout(module_.getDataLayout());
            for (const auto &bytes : optimized) {
                auto parsed = parse_module(bytes, context_);
                if (!parsed) {
                    result_.diagnostics.emplace_back(DiagnosticPhase::Backend,
                        "cannot read optimized codegen unit: " + toString(parsed.takeError()));
                    return result_;
                }
                if (Linker::linkModules(*combined, std::move(*parsed))) {
                    result_.diagnostics.emplace_back(
                        DiagnosticPhase::Backend, "cannot combine optimized codegen units");
                    return result_;
                }
            }
            verification.clear();
            if (verifyModule(*combined, &diagnostics)) {
                diagnostics.flush();
                result_.diagnostics.emplace_back(DiagnosticPhase::Backend,
                    "combined LLVM module verification failed: " + verification);
                return result_;
            }
            optimized_module_ = std::move(combined);
        }
        return result_;
    }

    if (const auto diagnostic = optimize_module(module_, *target_machine_, opt_level_)) {
        result_.diagnostics.emplace_back(DiagnosticPhase::Backend, *diagnostic);
        return result_;
    }

    if (retain_module_text_) {
        std::string text;
        raw_string_ostream output(text);
        module_.print(output, nullptr);
        output.flush();
        result_.module = std::move(text);
    }
    return result_;
}

std::string LlvmBackend::dispatch_key(
    TypeId effect, std::string_view operation, const std::vector<GenericArgument> &arguments)
{
    auto key = std::to_string(effect) + ":" + std::string(operation);
    for (const auto &argument : arguments)
        key += argument.is_type() ? ":t" + std::to_string(argument.type_id())
                                  : ":c" + argument.constant().canonical();
    return key;
}

std::size_t LlvmBackend::dispatch_slot(
    TypeId effect, std::string_view operation, const std::vector<GenericArgument> &arguments) const
{
    const auto found = effect_dispatch_slots_.find(dispatch_key(effect, operation, arguments));
    return found == effect_dispatch_slots_.end() ? std::numeric_limits<std::size_t>::max()
                                                 : found->second;
}

void LlvmBackend::initialize_effect_dispatch()
{
    std::vector<std::pair<TypeId, std::string>> keys;
    for (const auto &function : program_.functions) {
        for (const auto &block : function.blocks) {
            for (const auto &instruction : block.instructions) {
                if (instruction.opcode == MirOpcode::Perform && instruction.effect_type.has_value()
                    && instruction.effect_operation.has_value()) {
                    keys.emplace_back(*instruction.effect_type,
                        dispatch_key(*instruction.effect_type, *instruction.effect_operation,
                            instruction.generic_arguments));
                }
                if (instruction.opcode == MirOpcode::HandleBegin) {
                    for (const auto &binding : instruction.handler_bindings) {
                        for (const auto &operation : binding.operations)
                            keys.emplace_back(binding.effect_type,
                                dispatch_key(binding.effect_type, operation.name,
                                    operation.operation_arguments));
                    }
                }
            }
        }
    }
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    for (std::size_t index = 0; index < keys.size(); ++index) {
        effect_dispatch_slots_.emplace(keys[index].second, index);
        effect_dispatch_groups_[keys[index].first].push_back(index);
    }

    effect_dispatch_entry_type_ = StructType::create(context_, "ryo.effect.dispatch.entry");
    effect_dispatch_entry_type_->setBody(
        { PointerType::getUnqual(context_), PointerType::getUnqual(context_),
            PointerType::getUnqual(context_), PointerType::getUnqual(context_),
            PointerType::getUnqual(context_), Type::getInt64Ty(context_),
            PointerType::getUnqual(context_), PointerType::getUnqual(context_) },
        false);
    effect_dispatch_context_type_ = StructType::create(context_, "ryo.effect.context");
    effect_dispatch_context_type_->setBody({ PointerType::getUnqual(context_),
        ArrayType::get(effect_dispatch_entry_type_,
            static_cast<unsigned>(std::max<std::size_t>(1, keys.size()))) });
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
    auto *wrapper_type = FunctionType::get(
        Type::getVoidTy(context_), { pointer, pointer, pointer, pointer }, false);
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
    auto *invocation_type = task_invocation_type(context_);
    auto *previous_invocation
        = builder.CreateCall(module_.getFunction("ryo_rt_task_invocation_set"), { invocation });
    auto *handler_result_field = builder.CreateStructGEP(invocation_type, invocation, 4);
    auto *status_field = builder.CreateStructGEP(invocation_type, invocation, 5);
    auto *handler_result = builder.CreateLoad(pointer, handler_result_field);
    auto *status = builder.CreateLoad(pointer, status_field);
    std::vector<Value *> call_arguments { effect_context, invocation,
        ConstantPointerNull::get(pointer), ConstantPointerNull::get(pointer), status };
    if (abi.caller_metadata) {
        auto *field = builder.CreateStructGEP(invocation_type, invocation, 8);
        auto *metadata = builder.CreateLoad(pointer, field);
        call_arguments.push_back(metadata);
    }
    if (abi.closure)
        call_arguments.push_back(receiver_pointer);
    AllocaInst *sret = nullptr;
    if (abi.has_sret) {
        sret = builder.CreateAlloca(sret_storage_type(abi.result), nullptr, "handler.sret");
        call_arguments.insert(call_arguments.begin(), sret);
    }
    const auto argv_type = ArrayType::get(
        pointer, static_cast<unsigned>(std::max<std::size_t>(1, source->parameter_slots.size())));
    for (std::size_t index = 0; index < source->parameter_slots.size(); ++index) {
        const auto slot = source->parameter_slots[index];
        const auto type = source->slots[slot].type;
        const auto &parameter = abi.parameters[index];
        if (parameter.kind == ABIKind::Ignore)
            continue;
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
            auto *loaded
                = builder.CreateLoad(argument_type(type), storage_pointer, "handler.argument");
            call_arguments.push_back(coerce(loaded, parameter.llvm_type));
        }
    }
    auto *call = builder.CreateCall(function->second, call_arguments);
    call->setAttributes(abi.attributes);
    builder.CreateCall(module_.getFunction("ryo_rt_task_invocation_set"), { previous_invocation });
    auto *status_type
        = StructType::get(Type::getInt1Ty(context_), pointer, Type::getInt1Ty(context_));
    auto *suspended_flag = builder.CreateLoad(
        Type::getInt1Ty(context_), builder.CreateStructGEP(status_type, status, 0));
    auto *suspended = suspended_flag;
    auto *store_result_block = BasicBlock::Create(context_, "handler.result.store", wrapper);
    auto *finish = BasicBlock::Create(context_, "handler.result.finish", wrapper);
    builder.CreateCondBr(suspended, finish, store_result_block);
    builder.SetInsertPoint(store_result_block);
    if (abi.has_sret && sret != nullptr) {
        builder.CreateMemCpy(handler_result, Align(abi.result.alignment), sret,
            Align(abi.result.alignment),
            module_.getDataLayout().getTypeAllocSize(sret_storage_type(abi.result)));
    } else if (!call->getType()->isVoidTy()) {
        builder.CreateStore(call, handler_result);
    }
    builder.CreateBr(finish);
    builder.SetInsertPoint(finish);
    builder.CreateRetVoid();
    return wrapper;
}

std::optional<std::string> LlvmBackend::emit_object(const std::filesystem::path &path)
{
    if (target_machine_ == nullptr) {
        return std::string("cannot emit an object file without a valid target");
    }
    std::error_code error;
    raw_fd_ostream output(path.string(), error, sys::fs::OF_None);
    if (error)
        return "cannot write object file `" + path.string() + "`: " + error.message();
    legacy::PassManager passes;
    if (target_machine_->addPassesToEmitFile(
            passes, output, nullptr, CodeGenFileType::ObjectFile)) {
        return std::string("LLVM target cannot emit an object file");
    }
    passes.run(optimized_module_ ? *optimized_module_ : module_);
    output.flush();
    if (output.has_error())
        return "failed while writing object file `" + path.string() + "`";
    return std::nullopt;
}

std::optional<std::string> LlvmBackend::emit_objects(
    const std::filesystem::path &path, std::vector<std::filesystem::path> &object_paths)
{
    if (object_buffers_.empty()) {
        if (const auto diagnostic = emit_object(path))
            return diagnostic;
        object_paths.push_back(path);
        return std::nullopt;
    }

    object_paths.reserve(object_buffers_.size());
    for (std::size_t index = 0; index < object_buffers_.size(); ++index) {
        auto filename
            = path.stem().string() + ".cgu-" + std::to_string(index) + path.extension().string();
        auto &object = object_paths.emplace_back(path.parent_path() / filename);
        std::error_code error;
        raw_fd_ostream output(object.string(), error, sys::fs::OF_None);
        if (error)
            return "cannot write object file `" + object.string() + "`: " + error.message();
        const auto &bytes = object_buffers_[index];
        output.write(bytes.data(), bytes.size());
        output.close();
        if (output.has_error())
            return "LLVM failed while writing object file `" + object.string() + "`";
    }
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
    if (record->is_record()) {
        auto *storage = dyn_cast<StructType>(storage_type(id));
        if (storage == nullptr)
            return false;
        const auto *layout = module_.getDataLayout().getStructLayout(storage);
        for (unsigned index = 0; index < record->fields.size(); ++index) {
            const auto field_type = record->fields[index].type;
            const auto field_alignment
                = module_.getDataLayout().getABITypeAlign(storage_type(field_type)).value();
            const auto physical = physical_index(record->id, index);
            if (field_alignment > 1 && layout->getElementOffset(physical) % field_alignment != 0)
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
    // Raw narrow aggregate leaves can be promoted into different stack slots
    // by the caller and callee on AArch64 Darwin. Pass their storage by value.
    const auto narrow_leaf = [&](Type *type, const auto &self) -> bool {
        if (type->isIntegerTy())
            return type->getIntegerBitWidth() < 32;
        if (const auto *array = dyn_cast<ArrayType>(type))
            return array->getNumElements() != 0 && self(array->getElementType(), self);
        if (const auto *structure = dyn_cast<StructType>(type))
            return std::ranges::any_of(
                structure->elements(), [&](Type *element) { return self(element, self); });
        return false;
    };
    if (target_abi_ == TargetABI::AArch64 && module_.getTargetTriple().isOSDarwin()
        && narrow_leaf(storage, narrow_leaf))
        return false;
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

LlvmBackend::ABIArg LlvmBackend::classify_argument(
    TypeId id, const MirFunction *function, std::optional<SlotId> slot)
{
    ABIArg result;
    result.type = id;
    result.alignment = module_.getDataLayout().getABITypeAlign(storage_type(id)).value();
    static_cast<void>(function);
    static_cast<void>(slot);
    if (is_zero_sized(id)) {
        result.kind = ABIKind::Ignore;
        result.llvm_type = argument_type(id);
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
        return ABIArg { ABIKind::Direct, id, result_type, 1, { } };
    }
    ABIArg result = classify_argument(id);
    if (result.kind == ABIKind::ByVal) {
        result.kind = ABIKind::SRet;
        result.llvm_type = PointerType::getUnqual(context_);
        result.alignment = module_.getDataLayout().getABITypeAlign(storage_type(id)).value();
    }
    return result;
}

// C record classification is separate from Ryo's internal value ABI. Only
// naturally aligned, nonempty records validated by the frontend reach here.
LlvmBackend::ABIArg LlvmBackend::classify_c_value(TypeId id, bool returning)
{
    if (!is_aggregate_type(id) || is_unit_type(*semantic_type(id)))
        return returning ? classify_result(id) : classify_argument(id);
    ABIArg result;
    result.type = id;
    auto *storage = storage_type(id);
    const auto &layout = module_.getDataLayout();
    const auto size = layout.getTypeAllocSize(storage).getFixedValue();
    result.alignment = layout.getABITypeAlign(storage).value();
    const auto indirect = [&] {
        result.kind = returning                    ? ABIKind::SRet
            : target_abi_ == TargetABI::X86_64SysV ? ABIKind::ByVal
                                                   : ABIKind::Indirect;
        result.llvm_type = PointerType::getUnqual(context_);
        if (!returning && target_abi_ == TargetABI::X86_64SysV)
            result.alignment = std::max<std::uint64_t>(8, result.alignment);
        return result;
    };
    if (target_abi_ == TargetABI::X86_64Windows) {
        if (size != 1 && size != 2 && size != 4 && size != 8)
            return indirect();
        result.kind = ABIKind::Coerce;
        result.llvm_type = IntegerType::get(context_, size * 8);
        result.pieces = { result.llvm_type };
        return result;
    }
    std::vector<std::pair<Type *, std::uint64_t>> leaves;
    const auto flatten = [&](Type *type, std::uint64_t offset, const auto &self) -> void {
        if (auto *structure = dyn_cast<StructType>(type)) {
            const auto *fields = layout.getStructLayout(structure);
            for (unsigned index = 0; index < structure->getNumElements(); ++index)
                self(structure->getElementType(index), offset + fields->getElementOffset(index),
                    self);
        } else if (auto *array = dyn_cast<ArrayType>(type)) {
            // Only four elements are needed to disprove a homogeneous aggregate.
            // Large non-HFAs are indirect and never require traversing their arrays.
            const auto stride = layout.getTypeAllocSize(array->getElementType()).getFixedValue();
            for (std::uint64_t index = 0;
                index < array->getNumElements() && (size <= 16 || leaves.size() <= 4); ++index)
                self(array->getElementType(), offset + index * stride, self);
        } else {
            leaves.emplace_back(type, offset);
        }
    };
    flatten(storage, 0, flatten);
    if (target_abi_ == TargetABI::AArch64) {
        const bool hfa = !leaves.empty() && leaves.size() <= 4
            && (leaves.front().first->isFloatTy() || leaves.front().first->isDoubleTy())
            && std::ranges::all_of(
                leaves, [&](const auto &leaf) { return leaf.first == leaves.front().first; })
            && size
                == leaves.size() * layout.getTypeAllocSize(leaves.front().first).getFixedValue();
        result.kind = ABIKind::Coerce;
        if (hfa) {
            result.llvm_type = returning
                ? storage
                : static_cast<Type *>(ArrayType::get(leaves.front().first, leaves.size()));
        } else if (size <= 16) {
            result.llvm_type = size <= 8
                ? static_cast<Type *>(IntegerType::get(context_, returning ? size * 8 : 64))
                : static_cast<Type *>(ArrayType::get(Type::getInt64Ty(context_), 2));
        } else {
            return indirect();
        }
        result.pieces = { result.llvm_type };
        return result;
    }
    if (size > 16)
        return indirect();
    // SysV classifies each eightbyte. Integer fields dominate SSE fields in
    // the same eightbyte. The supported records contain no vector/x87 fields.
    leaves.clear();
    flatten(storage, 0, flatten);
    for (std::uint64_t offset = 0; offset < size; offset += 8) {
        bool integer = false;
        std::vector<std::pair<Type *, std::uint64_t>> floating;
        for (const auto &leaf : leaves) {
            const auto bytes = layout.getTypeStoreSize(leaf.first).getFixedValue();
            if (leaf.second >= offset + 8 || leaf.second + bytes <= offset)
                continue;
            if (leaf.first->isFloatingPointTy())
                floating.push_back(leaf);
            else
                integer = true;
        }
        Type *part;
        if (integer || floating.empty())
            part = IntegerType::get(context_, std::min<std::uint64_t>(8, size - offset) * 8);
        else if (floating.size() == 1)
            part = floating.front().first;
        else
            part = FixedVectorType::get(Type::getFloatTy(context_), 2);
        result.pieces.push_back(part);
    }
    result.kind = ABIKind::Coerce;
    result.llvm_type = result.pieces.size() == 1
        ? result.pieces.front()
        : static_cast<Type *>(StructType::get(context_, result.pieces));
    return result;
}

Value *LlvmBackend::abi_coerce(Value *value, Type *target)
{
    if (value->getType() == target)
        return value;
    const auto &layout = module_.getDataLayout();
    const auto size = std::max(layout.getTypeAllocSize(value->getType()).getFixedValue(),
        layout.getTypeAllocSize(target).getFixedValue());
    const auto alignment
        = std::max(layout.getABITypeAlign(value->getType()), layout.getABITypeAlign(target));
    auto *storage = create_alloca(
        ArrayType::get(Type::getInt8Ty(context_), size), alignment.value(), "c.abi.coerce");
    builder_.CreateMemSet(storage, builder_.getInt8(0), size, alignment);
    builder_.CreateStore(value, storage);
    return builder_.CreateLoad(target, storage);
}

LlvmBackend::FunctionABI LlvmBackend::function_abi(const MirFunction &function)
{
    FunctionABI result;
    result.external = function.external_symbol.has_value();
    result.closure = function.closure;
    // MIR analysis marks direct and transitive paths that need effect state.
    result.effect_context = !result.external && function.requires_effect_context;
    result.c_variadic = function.c_variadic;
    result.caller_metadata = program_.test_mode && !result.external
        && function.role != FunctionRole::TestEntry && function.role != FunctionRole::TestBody;
    for (const auto slot : function.parameter_slots) {
        if (slot < function.slots.size())
            result.parameters.push_back(function.external_c_abi
                    ? classify_c_value(function.slots[slot].type, false)
                    : classify_argument(function.slots[slot].type, &function, slot));
    }
    result.result = function.external_c_abi ? classify_c_value(function.return_type, true)
                                            : classify_result(function.return_type);
    result.has_sret = result.result.kind == ABIKind::SRet;
    if (result.has_sret) {
        AttrBuilder attributes(context_);
        attributes.addStructRetAttr(sret_storage_type(result.result));
        attributes.addAlignmentAttr(Align(result.result.alignment));
        result.attributes = result.attributes.addParamAttributes(context_, 0, attributes);
    }
    const auto extension = [&](const ABIArg &argument) -> std::optional<Attribute::AttrKind> {
        const auto *type = semantic_type(argument.type);
        if (!function.external_c_abi || !type || !type->layout
            || !argument.llvm_type->isIntegerTy())
            return std::nullopt;
        const auto &layout = *type->layout;
        const bool extend = target_abi_ == TargetABI::X86_64SysV
            || (target_abi_ == TargetABI::AArch64 && module_.getTargetTriple().isOSDarwin());
        // _Bool has byte storage but an i1 scalar ABI. Extension is target-specific:
        // Darwin AArch64 and x86-64 extend; AAPCS64 does not.
        if (layout.scalar_boolean)
            return extend || target_abi_ == TargetABI::X86_64Windows
                ? std::optional { Attribute::ZExt }
                : std::nullopt;
        if (extend && layout.scalar_bits.value_or(64) < 32)
            return layout.scalar_signed.value_or(false) ? Attribute::SExt : Attribute::ZExt;
        return std::nullopt;
    };
    if (const auto attr = extension(result.result))
        result.attributes = result.attributes.addRetAttribute(context_, *attr);
    unsigned index = (result.has_sret ? 1 : 0) + (result.effect_context ? 5 : 0)
        + result.caller_metadata + result.closure;
    unsigned integer_registers = result.has_sret ? 1 : 0;
    unsigned float_registers = 0;
    for (auto &parameter : result.parameters) {
        if (parameter.kind == ABIKind::Ignore)
            continue;
        if (function.external_c_abi && target_abi_ == TargetABI::X86_64SysV) {
            unsigned integers = 0, floats = 0;
            const auto count = [&](Type *type) {
                if (type->isFloatingPointTy() || type->isVectorTy())
                    ++floats;
                else
                    ++integers;
            };
            if (parameter.kind == ABIKind::Coerce)
                for (auto *piece : parameter.pieces)
                    count(piece);
            else if (parameter.kind == ABIKind::Direct)
                count(parameter.llvm_type);
            if (parameter.kind == ABIKind::Coerce
                && (integer_registers + integers > 6 || float_registers + floats > 8)) {
                parameter.kind = ABIKind::ByVal;
                parameter.llvm_type = PointerType::getUnqual(context_);
                parameter.alignment = std::max<std::uint64_t>(8, parameter.alignment);
            } else {
                integer_registers += integers;
                float_registers += floats;
            }
        }
        if (parameter.kind == ABIKind::ByVal) {
            AttrBuilder attributes(context_);
            attributes.addByValAttr(storage_type(parameter.type));
            attributes.addAlignmentAttr(Align(parameter.alignment));
            result.attributes = result.attributes.addParamAttributes(context_, index, attributes);
        }
        if (const auto attr = extension(parameter))
            result.attributes = result.attributes.addParamAttribute(context_, index, *attr);
        if (function.external_c_abi && target_abi_ == TargetABI::AArch64
            && !module_.getTargetTriple().isOSDarwin() && !module_.getTargetTriple().isOSWindows()
            && parameter.kind == ABIKind::Coerce) {
            AttrBuilder attributes(context_);
            attributes.addStackAlignmentAttr(
                Align(std::max<std::uint64_t>(8, parameter.alignment)));
            result.attributes = result.attributes.addParamAttributes(context_, index, attributes);
        }
        index += parameter.kind == ABIKind::Coerce && target_abi_ == TargetABI::X86_64SysV
            ? parameter.pieces.size()
            : 1;
    }
    return result;
}

const HIRType *LlvmBackend::semantic_type(TypeId id) const
{
    if (id >= program_.types.records.size())
        return nullptr;
    const auto *result = &program_.types.records[id];
    std::unordered_set<TypeId> visited;
    while (result->underlying.has_value() && visited.insert(result->id).second) {
        if (*result->underlying >= program_.types.records.size())
            break;
        result = &program_.types.records[*result->underlying];
    }
    return result;
}

std::optional<TypeId> LlvmBackend::pointer_pointee_for_alignment(TypeId id) const
{
    const auto *type = semantic_type(id);
    if (type == nullptr || type->kind != HIRType::Kind::Pointer || type->arguments.size() != 1)
        return std::nullopt;
    const auto pointee = type->arguments.front().type_id();
    const auto *pointee_type = semantic_type(pointee);
    if (pointee_type == nullptr || pointee_type->kind == HIRType::Kind::Void
        || pointee_type->kind == HIRType::Kind::Never
        || pointee_type->kind == HIRType::Kind::Inference
        || pointee_type->kind == HIRType::Kind::Common
        || (pointee_type->kind == HIRType::Kind::Named
            && pointee_type->declaration_kind == TypeDecl::Kind::Unknown))
        return std::nullopt;
    return pointee;
}

std::uint64_t LlvmBackend::location_alignment(const MirSlot &slot)
{
    if (slot.root_kind == LocationRootKind::Indirect && !slot.declared_alignment)
        return 1;
    if (slot.projections.empty())
        return slot.declared_alignment.value_or(language_layout(slot.type)
                .transform([](const StorageLayout &layout) { return layout.alignment; })
                .value_or(std::uint64_t { 1 }));
    TypeId current = slot.type;
    if (!slot.projections.empty() && current_mir_ != nullptr) {
        const auto root = std::find_if(current_mir_->slots.begin(), current_mir_->slots.end(),
            [&slot](const MirSlot &candidate) {
                return candidate.projections.empty() && candidate.root_kind == slot.root_kind
                    && candidate.root_declaration == slot.root_declaration;
            });
        if (root != current_mir_->slots.end())
            current = root->type;
    }
    auto guarantee = slot.declared_alignment.value_or(language_layout(current)
            .transform([](const StorageLayout &layout) { return layout.alignment; })
            .value_or(std::uint64_t { 1 }));
    for (const auto &projection : slot.projections) {
        const auto *record = semantic_type(current);
        if (projection.kind == LocationProjection::Kind::Field && record != nullptr) {
            if (const auto *field = field_record(current, projection.declaration);
                field != nullptr) {
                const auto field_layout
                    = field->declared_alignment.value_or(language_layout(field->type)
                            .transform([](const StorageLayout &layout) { return layout.alignment; })
                            .value_or(std::uint64_t { 1 }));
                guarantee = std::min(guarantee, field_layout);
                current = field->type;
            }
        } else if (projection.kind == LocationProjection::Kind::TupleElement && record != nullptr) {
            current = record->arguments[projection.declaration].type_id();
            if (const auto &layout = language_layout(current))
                guarantee = std::min(guarantee, layout->alignment);
        } else if (projection.kind == LocationProjection::Kind::Index && record != nullptr
            && !record->arguments.empty()) {
            current = record->arguments.front().type_id();
        }
    }
    return guarantee;
}

const TypeLayoutFacts *LlvmBackend::layout_input(TypeId id) const
{
    if (id >= program_.types.records.size() || !program_.types.records[id].layout.has_value())
        return nullptr;
    return &*program_.types.records[id].layout;
}

const HIRField *LlvmBackend::field_record(TypeId type, DeclarationId declaration) const
{
    const auto *record = semantic_type(type);
    if (record == nullptr)
        return nullptr;
    const auto found = std::ranges::find_if(record->fields,
        [declaration](const HIRField &field) { return field.declaration == declaration; });
    return found == record->fields.end() ? nullptr : &*found;
}

const HIRVariant *LlvmBackend::variant_record(TypeId type, DeclarationId declaration) const
{
    const auto *record = semantic_type(type);
    if (record == nullptr)
        return nullptr;
    const auto found = std::find_if(record->variants.begin(), record->variants.end(),
        [declaration](const HIRVariant &variant) { return variant.declaration == declaration; });
    return found == record->variants.end() ? nullptr : &*found;
}

std::optional<BigInt> LlvmBackend::enum_variant_value(TypeId type, DeclarationId declaration) const
{
    const auto *variant = variant_record(type, declaration);
    return variant && variant->value ? concrete_integer(*variant->value) : std::nullopt;
}

std::optional<unsigned> LlvmBackend::field_index(TypeId type, DeclarationId declaration) const
{
    const auto *record = semantic_type(type);
    if (record == nullptr)
        return std::nullopt;
    for (unsigned index = 0; index < record->fields.size(); ++index) {
        if (record->fields[index].declaration == declaration)
            return physical_index(record->id, index);
    }
    return std::nullopt;
}

unsigned LlvmBackend::physical_index(TypeId type, unsigned index) const
{
    const auto found = storage_field_indices_.find(type);
    return found == storage_field_indices_.end() ? index : found->second[index];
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

const HIRType *LlvmBackend::mir_type(TypeId id) const
{
    return id < program_.types.records.size() ? &program_.types.records[id] : nullptr;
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
    return record != nullptr
        && ((*record).kind == HIRType::Kind::Array || (*record).kind == HIRType::Kind::Tuple
            || ((*record).kind == HIRType::Kind::Named
                && (record->is_record() || record->declaration_kind == TypeDecl::Kind::Enum)));
}

Type *LlvmBackend::slot_value_type(const MirSlot &slot)
{
    auto *type = storage_type(slot.type);
    return type->isVoidTy() ? Type::getInt8Ty(context_) : type;
}

StructType *LlvmBackend::aggregate_storage(TypeId id, ArrayRef<Type *> fields, StructType *named)
{
    const auto make_struct = [&](ArrayRef<Type *> members, bool packed) {
        if (!named)
            return StructType::get(context_, members, packed);
        named->setBody(members, packed);
        return named;
    };
    // A nested packed LLVM type can have a smaller ABI alignment than its
    // language layout. Check the actual offsets even on unannotated parents.
    const auto &layout = language_layout(id);
    if (!layout)
        return make_struct(fields, false);
    const auto &data = module_.getDataLayout();
    const auto *natural = data.getStructLayout(StructType::get(context_, fields));
    if (natural->getSizeInBytes() == layout->size
        && std::ranges::equal(natural->getMemberOffsets(), layout->field_offsets))
        return make_struct(fields, false);

    std::vector<Type *> padded;
    auto &indices = storage_field_indices_[id];
    indices.reserve(fields.size());
    std::uint64_t offset = 0;
    for (std::size_t index = 0; index < fields.size(); ++index) {
        const auto field_offset = layout->field_offsets[index];
        if (field_offset > offset)
            padded.push_back(ArrayType::get(Type::getInt8Ty(context_), field_offset - offset));
        indices.push_back(static_cast<unsigned>(padded.size()));
        padded.push_back(fields[index]);
        offset = field_offset + data.getTypeAllocSize(fields[index]).getFixedValue();
    }
    if (layout->size > offset)
        padded.push_back(ArrayType::get(Type::getInt8Ty(context_), layout->size - offset));
    return make_struct(padded, true);
}

Type *LlvmBackend::storage_type(TypeId id)
{
    if (const auto found = storage_types_.find(id); found != storage_types_.end()) {
        return found->second;
    }
    const auto *record = mir_type(id);
    if (record == nullptr)
        return Type::getInt8Ty(context_);
    const auto &expression = (*record);
    Type *result = nullptr;
    switch (expression.kind) {
    case HIRType::Kind::Inference:
    case HIRType::Kind::Common:
        llvm_unreachable("concrete MIR requires resolved common types");
    case HIRType::Kind::Never:
        result = Type::getVoidTy(context_);
        break;
    case HIRType::Kind::Void:
        llvm_unreachable("incomplete types have no storage representation");
    case HIRType::Kind::Pointer:
    case HIRType::Kind::CFunction:
        result = PointerType::getUnqual(context_);
        break;
    case HIRType::Kind::Function:
        result = StructType::get(
            context_, { PointerType::getUnqual(context_), PointerType::getUnqual(context_) });
        break;
    case HIRType::Kind::Slice:
        // Slice's source representation is semantic. This backend chooses a
        // pair of pointer-sized fields, without making that layout a language
        // or ABI guarantee.
        result = StructType::get(context_,
            { PointerType::getUnqual(context_),
                IntegerType::get(context_, module_.getDataLayout().getPointerSizeInBits()) },
            false);
        break;
    case HIRType::Kind::Tuple: {
        std::vector<Type *> components;
        components.reserve(expression.arguments.size());
        for (const auto &component : expression.arguments)
            components.push_back(storage_type(component.type_id()));
        result = aggregate_storage(id, components);
        break;
    }
    case HIRType::Kind::Array: {
        assert(expression.arguments.size() == 1 && expression.array_length);
        const auto count = concrete_integer(*expression.array_length)->to_uint64();
        assert(count && "concrete MIR must have a valid array length");
        result = ArrayType::get(storage_type(expression.arguments.front().type_id()), *count);
    } break;
    case HIRType::Kind::Named:
        if (const auto *input = layout_input(id); input != nullptr && input->scalar_floating) {
            switch (input->scalar_bits.value_or(0)) {
            case 32:
                result = Type::getFloatTy(context_);
                break;
            case 64:
                result = Type::getDoubleTy(context_);
                break;
            case 128:
                result = Type::getFP128Ty(context_);
                break;
            default:
                llvm_unreachable("unsupported floating-point primitive width");
            }
        } else if (const auto *input = layout_input(id);
            input != nullptr && (input->scalar_bits.has_value() || input->pointer_sized)) {
            result = IntegerType::get(context_,
                input->pointer_sized        ? module_.getDataLayout().getPointerSizeInBits()
                    : input->scalar_boolean ? 8
                                            : *input->scalar_bits);
        } else if (record->underlying.has_value()) {
            result = storage_type(*record->underlying);
        } else if (record->is_record()) {
            auto *structure = StructType::create(context_, "ryo.storage." + std::to_string(id));
            storage_types_.emplace(id, structure);
            std::vector<Type *> fields;
            fields.reserve(record->fields.size());
            for (const auto &field : record->fields)
                fields.push_back(slot_value_type(MirSlot { .type = field.type }));
            return aggregate_storage(id, fields, structure);
        } else if (record->declaration_kind == TypeDecl::Kind::Enum) {
            auto *enum_type = StructType::create(context_, "ryo.storage." + std::to_string(id));
            storage_types_.emplace(id, enum_type);
            auto *tag_type = Type::getInt32Ty(context_);
            if (record->enum_underlying)
                tag_type = cast<IntegerType>(storage_type(*record->enum_underlying));
            if (record->enum_underlying) {
                // Integer-backed enums have exactly their declared integer
                // representation. Payload storage is forbidden by the
                // frontend, so retaining the ordinary tag/payload pair would
                // make sizeof(enum) disagree with sizeof(underlying).
                enum_type->setBody({ tag_type }, false);
                EnumLayout layout;
                layout.storage = enum_type;
                layout.tag_type = tag_type;
                enum_layouts_.insert_or_assign(id, std::move(layout));
                return enum_type;
            }
            const bool typed_payload = program_.error_results.contains(id);
            if (typed_payload) {
                std::vector<Type *> payload_fields;
                payload_fields.reserve(record->variants.size());
                std::vector<unsigned> variant_fields;
                variant_fields.reserve(record->variants.size());
                for (unsigned index = 0; index < record->variants.size(); ++index) {
                    const auto &variant = record->variants[index];
                    variant_fields.push_back(index);
                    payload_fields.push_back(
                        variant.payload.has_value() && !is_zero_sized(*variant.payload)
                            ? argument_type(*variant.payload)
                            : Type::getInt8Ty(context_));
                }
                auto *payload_storage
                    = StructType::create(context_, "ryo.error.payload." + std::to_string(id));
                payload_storage->setBody(payload_fields, false);
                enum_type->setBody({ tag_type, payload_storage }, false);
                if (const auto layout = language_layout(id)) {
                    const auto current_size
                        = module_.getDataLayout().getTypeAllocSize(enum_type).getFixedValue();
                    if (layout->size > current_size)
                        enum_type->setBody({ tag_type, payload_storage,
                                               ArrayType::get(Type::getInt8Ty(context_),
                                                   layout->size - current_size) },
                            false);
                }
                EnumLayout layout;
                layout.storage = enum_type;
                layout.payload_storage = payload_storage;
                layout.tag_type = tag_type;
                layout.typed_payload = true;
                layout.variant_fields = std::move(variant_fields);
                layout.payload_index = 1;
                const auto *struct_layout = module_.getDataLayout().getStructLayout(enum_type);
                layout.payload_offset = struct_layout->getElementOffset(layout.payload_index);
                layout.payload_alignment
                    = module_.getDataLayout().getABITypeAlign(payload_storage).value();
                enum_layouts_.insert_or_assign(id, std::move(layout));
                return enum_type;
            }
            std::uint64_t payload_size = 1;
            std::uint64_t payload_align = 1;
            Type *alignment_type = Type::getInt8Ty(context_);
            for (const auto &variant : record->variants) {
                if (variant.payload.has_value()) {
                    const auto payload_type = argument_type(*variant.payload);
                    payload_size = std::max(payload_size,
                        module_.getDataLayout().getTypeAllocSize(payload_type).getFixedValue());
                    const auto alignment
                        = module_.getDataLayout().getABITypeAlign(payload_type).value();
                    if (alignment > payload_align) {
                        payload_align = alignment;
                        alignment_type = payload_type;
                    }
                }
            }
            // Byte arrays make SROA split aggregate copies into individual bytes.
            // Chunks divide the payload alignment, so rounding to whole chunks
            // only consumes existing tail padding and preserves the layout.
            const auto chunk_size = std::min<std::uint64_t>(payload_align, 8);
            auto *chunk_type = IntegerType::get(context_, static_cast<unsigned>(chunk_size * 8));
            auto *payload_storage = StructType::get(context_,
                { ArrayType::get(alignment_type, 0),
                    ArrayType::get(chunk_type, divideCeil(payload_size, chunk_size)) },
                false);
            assert(module_.getDataLayout().getTypeAllocSize(payload_storage).getFixedValue()
                == alignTo(payload_size, payload_align));
            assert(
                module_.getDataLayout().getABITypeAlign(payload_storage).value() == payload_align);
            enum_type->setBody({ tag_type, payload_storage }, false);
            if (const auto layout = language_layout(id)) {
                const auto current_size
                    = module_.getDataLayout().getTypeAllocSize(enum_type).getFixedValue();
                if (layout->size > current_size)
                    enum_type->setBody({ tag_type, payload_storage,
                                           ArrayType::get(Type::getInt8Ty(context_),
                                               layout->size - current_size) },
                        false);
            }
            EnumLayout layout;
            layout.storage = enum_type;
            layout.payload_storage = payload_storage;
            layout.tag_type = tag_type;
            layout.payload_index = 1;
            layout.payload_alignment = payload_align;
            layout.payload_offset
                = module_.getDataLayout().getStructLayout(enum_type)->getElementOffset(
                    layout.payload_index);
            enum_layouts_.insert_or_assign(id, layout);
            return enum_type;
        } else if (record->declaration_kind == TypeDecl::Kind::Unknown) {
            llvm_unreachable("incomplete types have no storage representation");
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
    else if ((*record).kind == HIRType::Kind::Pointer)
        result = PointerType::getUnqual(context_);
    else if (is_unit_type(*record) || (*record).kind == HIRType::Kind::Never)
        result = Type::getVoidTy(context_);
    else if (const auto *input = layout_input(id); input != nullptr && input->scalar_boolean)
        result = Type::getInt1Ty(context_);
    else if ((*record).kind == HIRType::Kind::Named && record->underlying.has_value())
        result = value_type(*record->underlying);
    else
        result = storage_type(id);
    value_types_.emplace(id, result);
    return result;
}

Type *LlvmBackend::argument_type(TypeId id)
{
    auto *result = value_type(id);
    if (!result->isVoidTy())
        return result;
    const auto *record = semantic_type(id);
    return record != nullptr && is_unit_type(*record) ? storage_type(id)
                                                      : Type::getInt8Ty(context_);
}

bool LlvmBackend::is_zero_sized(TypeId id)
{
    auto *type = storage_type(id);
    return type != nullptr
        && (type->isVoidTy()
            || (type->isSized()
                && module_.getDataLayout().getTypeAllocSize(type).getFixedValue() == 0));
}

Value *LlvmBackend::undef(Type *type)
{
    return type == nullptr || type->isVoidTy() ? nullptr : UndefValue::get(type);
}

Value *LlvmBackend::create_alloca(Type *type, std::uint64_t alignment, const Twine &name)
{
    // Fixed invocation storage and scratch buffers are reusable at each site.
    // Fresh source objects with overlapping lifetimes are allocated separately.
    auto &entry = builder_.GetInsertBlock()->getParent()->getEntryBlock();
    if (current_mir_ != nullptr && current_mir_->requires_persistent_continuation
        && continuation_owner_ != nullptr && continuation_owner_anchor_ != nullptr
        && continuation_owner_function_ == &*entry.getParent()) {
        const auto size = module_.getDataLayout().getTypeAllocSize(type).getFixedValue();
        const auto effective_alignment
            = alignment == 0 ? module_.getDataLayout().getABITypeAlign(type).value() : alignment;
        const auto site_prefix = (static_cast<std::uint64_t>(current_mir_->id) << 32)
            | (lowering_continuation_ ? (std::uint64_t { 1 } << 31) : 0);
        if (continuation_allocation_site_ >= (std::uint64_t { 1 } << 31)) {
            result_.diagnostics.emplace_back(DiagnosticPhase::Backend,
                "continuation function has too many persistent allocation sites");
            return UndefValue::get(PointerType::getUnqual(context_));
        }
        auto insert_point = continuation_owner_anchor_->getIterator();
        ++insert_point;
        IRBuilder<> frame_builder(&entry, insert_point);
        auto *pointer = PointerType::getUnqual(context_);
        auto allocation = frame_builder.CreateCall(
            module_.getOrInsertFunction("ryo_rt_continuation_owner_alloc",
                FunctionType::get(pointer,
                    { pointer, Type::getInt64Ty(context_), Type::getInt64Ty(context_),
                        Type::getInt64Ty(context_) },
                    false)),
            { continuation_owner_,
                ConstantInt::get(Type::getInt64Ty(context_),
                    site_prefix
                        | (continuation_allocation_site_++
                            | (lowering_continuation_ ? (std::uint64_t { 1 } << 31) : 0))),
                ConstantInt::get(Type::getInt64Ty(context_), std::max<std::uint64_t>(1, size)),
                ConstantInt::get(Type::getInt64Ty(context_), effective_alignment) },
            name + ".persistent");
        return allocation;
    }
    IRBuilder<> frame_builder(&entry, entry.begin());
    auto *allocation = frame_builder.CreateAlloca(type, nullptr, name);
    if (alignment > 1)
        allocation->setAlignment(Align(alignment));
    return allocation;
}

void LlvmBackend::leave_continuation_owner(bool release, bool keep)
{
    if (continuation_owner_ == nullptr)
        return;
    if (release)
        builder_.CreateCall(
            module_.getFunction("ryo_rt_continuation_owner_release"), { continuation_owner_ });
    else if (keep)
        builder_.CreateCall(
            module_.getFunction("ryo_rt_continuation_owner_keep"), { continuation_owner_ });
    builder_.CreateCall(
        module_.getFunction("ryo_rt_continuation_owner_leave"), { continuation_owner_ });
}

Value *LlvmBackend::coerce(Value *value, Type *expected)
{
    if (value == nullptr || expected == nullptr || expected->isVoidTy())
        return nullptr;
    if (value->getType() == expected)
        return value;
    if (value->getType()->isIntegerTy() && expected->isIntegerTy()) {
        return builder_.CreateIntCast(value, expected, !value->getType()->isIntegerTy(1));
    }
    if (value->getType()->isPointerTy() && expected->isPointerTy()) {
        return builder_.CreateBitCast(value, expected);
    }
    result_.diagnostics.emplace_back(
        DiagnosticPhase::Backend, "MIR type verification missed an LLVM type mismatch");
    return undef(expected);
}

Value *LlvmBackend::enum_address(TypeId type, Value *value)
{
    if (value == nullptr)
        return nullptr;
    if (value->getType()->isPointerTy())
        return value;
    auto *temporary = create_alloca(storage_type(type), 0, "enum.address");
    builder_.CreateStore(value, temporary);
    return temporary;
}

Value *LlvmBackend::enum_tag(TypeId type, Value *value)
{
    if (value == nullptr)
        return nullptr;
    const auto *layout = enum_layout(type);
    if (layout == nullptr)
        return nullptr;
    if (!value->getType()->isPointerTy()) {
        return builder_.CreateExtractValue(value, { 0 }, "enum.tag.value");
    }
    return builder_.CreateLoad(layout->tag_type, enum_tag_address(type, value), "enum.tag.value");
}

Value *LlvmBackend::equal_value(TypeId type, Value *left, Value *right)
{
    const auto *record = semantic_type(type);
    if (record == nullptr)
        return builder_.getFalse();
    if (is_unit_type(*record))
        return builder_.getTrue();
    if (left->getType()->isFP128Ty()) {
        auto *bits = IntegerType::get(context_, 128);
        auto *left_bits = builder_.CreateBitCast(left, bits);
        auto *right_bits = builder_.CreateBitCast(right, bits);
        auto comparison = module_.getOrInsertFunction(
            "ryo_rt_f128_compare", FunctionType::get(builder_.getInt32Ty(), { bits, bits }, false));
        auto *order = builder_.CreateCall(comparison, { left_bits, right_bits });
        return builder_.CreateICmpEQ(order, builder_.getInt32(0), "float.equal");
    }
    if (left->getType()->isFloatingPointTy())
        return builder_.CreateFCmpOEQ(left, right, "float.equal");
    if (left->getType()->isIntegerTy() || left->getType()->isPointerTy())
        return builder_.CreateICmpEQ(left, right, "value.equal");
    result_.diagnostics.emplace_back(DiagnosticPhase::Backend,
        "equality lowering has no representation for `" + program_.types.display(type) + "`");
    return builder_.getFalse();
}

Type *LlvmBackend::sret_storage_type(const LlvmBackend::ABIArg &result)
{
    return storage_type(result.type);
}

void LlvmBackend::declare_runtime()
{
    auto *ptr = PointerType::getUnqual(context_);
    module_.getOrInsertFunction(
        "ryo_rt_continuation_owner_create", FunctionType::get(ptr, { }, false));
    module_.getOrInsertFunction("ryo_rt_continuation_owner_alloc",
        FunctionType::get(ptr,
            { ptr, Type::getInt64Ty(context_), Type::getInt64Ty(context_),
                Type::getInt64Ty(context_) },
            false));
    for (const auto *name : { "ryo_rt_continuation_owner_enter", "ryo_rt_continuation_owner_leave",
             "ryo_rt_continuation_owner_keep", "ryo_rt_continuation_owner_release" }) {
        auto function = module_.getOrInsertFunction(
            name, FunctionType::get(Type::getVoidTy(context_), { ptr }, false));
        dyn_cast<Function>(function.getCallee())->addFnAttr(Attribute::NoUnwind);
    }
    module_.getOrInsertFunction(
        "ryo_rt_task_invocation_set", FunctionType::get(ptr, { ptr }, false));
    auto panic = module_.getOrInsertFunction(
        "ryo_rt_abort", FunctionType::get(Type::getVoidTy(context_), { }, false));
    auto *panic_function = dyn_cast<Function>(panic.getCallee());
    panic_function->addFnAttr(Attribute::NoReturn);
    panic_function->addFnAttr(Attribute::NoUnwind);
    panic_function->addFnAttr(Attribute::Cold);
    auto panic_at = module_.getOrInsertFunction("ryo_rt_abort_at",
        FunctionType::get(Type::getVoidTy(context_), { ptr, Type::getInt64Ty(context_) }, false));
    auto *panic_at_function = dyn_cast<Function>(panic_at.getCallee());
    panic_at_function->addFnAttr(Attribute::NoReturn);
    panic_at_function->addFnAttr(Attribute::NoUnwind);
    panic_at_function->addFnAttr(Attribute::Cold);
    for (const auto *name : { "ryo_rt_trace_enter", "ryo_rt_trace_leave" }) {
        auto trace = module_.getOrInsertFunction(
            name, FunctionType::get(Type::getVoidTy(context_), { ptr }, false));
        dyn_cast<Function>(trace.getCallee())->addFnAttr(Attribute::NoUnwind);
    }
    auto write = module_.getOrInsertFunction("ryo_rt_write",
        FunctionType::get(Type::getInt64Ty(context_),
            { IntegerType::get(context_, module_.getDataLayout().getPointerSizeInBits()), ptr,
                Type::getInt64Ty(context_), PointerType::get(context_, 0) },
            false));
    dyn_cast<Function>(write.getCallee())->addFnAttr(Attribute::NoUnwind);
    module_.getOrInsertFunction("ryo_rt_error_trace_start",
        FunctionType::get(Type::getVoidTy(context_), { ptr, Type::getInt64Ty(context_) }, false));
    module_.getOrInsertFunction("ryo_rt_error_trace_write_stderr",
        FunctionType::get(Type::getVoidTy(context_), { }, false));
    module_.getOrInsertFunction(
        "ryo_rt_error_trace_clear", FunctionType::get(Type::getVoidTy(context_), { }, false));
}

void LlvmBackend::annotate_runtime_attributes()
{
    if (auto *function = module_.getFunction("ryo_rt_alloc")) {
        function->addFnAttr(Attribute::NoUnwind);
        function->addRetAttr(Attribute::NoAlias);
        function->addFnAttr(Attribute::getWithAllocSizeArgs(context_, 0, std::nullopt));
        function->addParamAttr(1, Attribute::AllocAlign);
        function->addFnAttr(Attribute::getWithAllocKind(
            context_, AllocFnKind::Alloc | AllocFnKind::Uninitialized | AllocFnKind::Aligned));
    }
}

void LlvmBackend::declare_global_initializer()
{
    const auto found = std::ranges::find_if(program_.functions,
        [](const MirFunction &function) { return function.role == FunctionRole::Initializer; });
    if (found == program_.functions.end())
        return;
    auto *signature = FunctionType::get(Type::getVoidTy(context_), { }, false);
    auto *wrapper
        = Function::Create(signature, GlobalValue::InternalLinkage, "ryo.initialize", module_);
    IRBuilder<> builder(BasicBlock::Create(context_, "entry", wrapper));
    auto *pointer = PointerType::getUnqual(context_);
    auto *null = ConstantPointerNull::get(pointer);
    std::vector<Value *> arguments;
    if (function_abis_.at(found->id).effect_context) {
        auto *status_type
            = StructType::get(Type::getInt1Ty(context_), pointer, Type::getInt1Ty(context_));
        auto *status = builder.CreateAlloca(status_type);
        builder.CreateStore(Constant::getNullValue(status_type), status);
        arguments = { null, null, null, null, status };
    }
    if (function_abis_.at(found->id).caller_metadata)
        arguments.push_back(source_metadata(found->name));
    auto *success = entry_call(builder, *found, std::move(arguments));
    if (found->logical_return_type) {
        auto *done = BasicBlock::Create(context_, "initialized", wrapper);
        auto *failed = BasicBlock::Create(context_, "initialization.failed", wrapper);
        builder.CreateCondBr(
            success, done, failed, MDBuilder(context_).createBranchWeights(2000, 1));
        builder.SetInsertPoint(failed);
        builder.CreateCall(module_.getFunction("ryo_rt_abort"));
        builder.CreateUnreachable();
        builder.SetInsertPoint(done);
    }
    builder.CreateRetVoid();
    appendToGlobalCtors(module_, wrapper, 65535);
}

Value *LlvmBackend::entry_call(
    IRBuilder<> &builder, const MirFunction &function, std::vector<Value *> arguments)
{
    const auto &abi = function_abis_.at(function.id);
    Value *storage = nullptr;
    if (abi.has_sret) {
        storage = builder.CreateAlloca(sret_storage_type(abi.result), nullptr, "entry.result");
        arguments.insert(arguments.begin(), storage);
    }
    auto *call = builder.CreateCall(functions_.at(function.id), arguments);
    call->setAttributes(abi.attributes);
    if (!function.logical_return_type)
        return call;
    const auto saved = builder_.saveIP();
    builder_.SetInsertPoint(builder.GetInsertBlock());
    Value *result = storage
        ? static_cast<Value *>(builder_.CreateLoad(sret_storage_type(abi.result), storage))
        : call;
    if (abi.result.kind == ABIKind::Coerce)
        result = abi_coerce(result, argument_type(function.return_type));
    const auto &layout = program_.error_results.at(function.return_type);
    Value *success = builder_.CreateICmpEQ(enum_tag(function.return_type, result),
        builder_.getInt32(*variant_index(function.return_type, layout.success)));
    if (!is_unit_type(*semantic_type(*function.logical_return_type))) {
        auto *address = enum_payload_address(
            function.return_type, enum_address(function.return_type, result), layout.success);
        auto *value = builder_.CreateLoad(argument_type(*function.logical_return_type), address);
        success = builder_.CreateSelect(success, value, builder_.getFalse());
    }
    builder_.restoreIP(saved);
    return success;
}

void LlvmBackend::declare_program_entry()
{
    if (program_.test_mode) {
        auto *pointer = PointerType::getUnqual(context_);
        auto *entry_type = FunctionType::get(
            Type::getInt32Ty(context_), { Type::getInt32Ty(context_), pointer }, false);
        auto *entry = Function::Create(entry_type, GlobalValue::ExternalLinkage, "main", module_);
        auto *block = BasicBlock::Create(context_, "entry", entry);
        IRBuilder<> entry_builder(block);
        auto process_init = module_.getOrInsertFunction("ryo_rt_process_init",
            FunctionType::get(
                Type::getVoidTy(context_), { Type::getInt32Ty(context_), pointer }, false));
        entry_builder.CreateCall(process_init, { entry->getArg(0), entry->getArg(1) });
        auto *status_type
            = StructType::get(Type::getInt1Ty(context_), pointer, Type::getInt1Ty(context_));
        auto *status = entry_builder.CreateAlloca(status_type, nullptr, "test.status");
        entry_builder.CreateStore(Constant::getNullValue(status_type), status);
        auto write = module_.getFunction("ryo_rt_write");
        auto *handle_type
            = IntegerType::get(context_, module_.getDataLayout().getPointerSizeInBits());
        Value *all_passed = entry_builder.getTrue();
        for (const auto &test : program_.functions) {
            if (test.role != FunctionRole::TestEntry)
                continue;
            const auto found = functions_.find(test.id);
            if (found == functions_.end()) {
                result_.diagnostics.emplace_back(
                    DiagnosticPhase::Backend, "test entry was not emitted");
                return;
            }
            entry_builder.CreateStore(Constant::getNullValue(status_type), status);
            std::vector<Value *> test_arguments { ConstantPointerNull::get(pointer),
                ConstantPointerNull::get(pointer), ConstantPointerNull::get(pointer),
                ConstantPointerNull::get(pointer), status };
            if (!function_abis_.at(test.id).effect_context)
                test_arguments.clear();
            if (function_abis_.at(test.id).caller_metadata)
                test_arguments.push_back(ConstantPointerNull::get(pointer));
            auto *test_result = entry_call(entry_builder, test, std::move(test_arguments));
            auto *passed_block = BasicBlock::Create(context_, "test.passed", entry);
            auto *failed_block = BasicBlock::Create(context_, "test.failed", entry);
            auto *next_block = BasicBlock::Create(context_, "test.next", entry);
            entry_builder.CreateCondBr(test_result, passed_block, failed_block);
            const auto emit_report = [&](BasicBlock *report_block, std::string_view prefix) {
                entry_builder.SetInsertPoint(report_block);
                const auto message = std::string(prefix) + test.test_origin->display_name + "\n";
                auto *data = ConstantDataArray::getString(context_, message, true);
                auto *global = new GlobalVariable(module_, data->getType(), true,
                    GlobalValue::PrivateLinkage, data, "test.report");
                global->setUnnamedAddr(GlobalValue::UnnamedAddr::Global);
                Constant *indices[] { entry_builder.getInt32(0), entry_builder.getInt32(0) };
                auto *text
                    = ConstantExpr::getInBoundsGetElementPtr(data->getType(), global, indices);
                entry_builder.CreateCall(write,
                    { ConstantInt::get(handle_type, 1), text,
                        entry_builder.getInt64(message.size()),
                        ConstantPointerNull::get(PointerType::get(context_, 0)) });
                entry_builder.CreateBr(next_block);
            };
            emit_report(passed_block, "PASS ");
            entry_builder.SetInsertPoint(failed_block);
            entry_builder.CreateBr(next_block);
            entry_builder.SetInsertPoint(next_block);
            all_passed = entry_builder.CreateAnd(all_passed, test_result);
        }
        entry_builder.CreateRet(entry_builder.CreateSelect(
            all_passed, entry_builder.getInt32(0), entry_builder.getInt32(1)));
        return;
    }
    const auto found = std::find_if(program_.functions.begin(), program_.functions.end(),
        [](const MirFunction &function) { return function.role == FunctionRole::Entry; });
    if (found == program_.functions.end()) {
        result_.diagnostics.emplace_back(
            DiagnosticPhase::Backend, "compilation unit has no `main` function");
        return;
    }
    auto *pointer = PointerType::getUnqual(context_);
    auto *entry_type = FunctionType::get(
        Type::getInt32Ty(context_), { Type::getInt32Ty(context_), pointer }, false);
    auto *entry = Function::Create(entry_type, GlobalValue::ExternalLinkage, "main", module_);
    auto *block = BasicBlock::Create(context_, "entry", entry);
    IRBuilder<> entry_builder(block);
    auto process_init = module_.getOrInsertFunction("ryo_rt_process_init",
        FunctionType::get(
            Type::getVoidTy(context_), { Type::getInt32Ty(context_), pointer }, false));
    entry_builder.CreateCall(process_init, { entry->getArg(0), entry->getArg(1) });
    std::vector<Value *> arguments;
    if (function_abis_.at(found->id).effect_context) {
        auto *status_type
            = StructType::get(Type::getInt1Ty(context_), pointer, Type::getInt1Ty(context_));
        auto *status = entry_builder.CreateAlloca(status_type);
        entry_builder.CreateStore(Constant::getNullValue(status_type), status);
        auto *null = ConstantPointerNull::get(pointer);
        arguments = { null, null, null, null, status };
    }
    auto *success = entry_call(entry_builder, *found, std::move(arguments));
    entry_builder.CreateRet(
        entry_builder.CreateSelect(success, entry_builder.getInt32(0), entry_builder.getInt32(1)));
}

LlvmBackend::FunctionABI LlvmBackend::indirect_call_abi(TypeId id)
{
    const auto &type = *semantic_type(id);
    MirFunction signature;
    signature.closure = type.kind == HIRType::Kind::Function;
    if (!signature.closure)
        signature.external_symbol = "";
    signature.external_c_abi = !signature.closure;
    signature.requires_effect_context
        = signature.closure && std::ranges::any_of(type.function_effects, [&](TypeId effect) {
              return program_.types.records[program_.types.resolve_alias(effect)].effect_kind
                  == HIRType::EffectKind::Ordinary;
          });
    signature.c_variadic = type.c_variadic;
    signature.return_type = type.arguments.front().type_id();
    if (signature.closure)
        if (const auto result = program_.error_result_for(signature.return_type))
            signature.return_type = *result;
    for (std::size_t index = 1; index < type.arguments.size(); ++index) {
        signature.parameter_slots.push_back(signature.slots.size());
        MirSlot slot;
        slot.type = type.arguments[index].type_id();
        signature.slots.push_back(slot);
    }
    return function_abi(signature);
}

FunctionType *LlvmBackend::abi_signature(const FunctionABI &abi)
{
    auto *pointer = PointerType::getUnqual(context_);
    std::vector<Type *> parameters;
    if (abi.has_sret)
        parameters.push_back(pointer);
    parameters.insert(parameters.end(),
        (abi.effect_context ? 5 : 0) + abi.caller_metadata + abi.closure, pointer);
    for (const auto &parameter : abi.parameters) {
        if (parameter.kind == ABIKind::Ignore)
            continue;
        if (parameter.kind == ABIKind::Coerce && target_abi_ == TargetABI::X86_64SysV)
            parameters.insert(parameters.end(), parameter.pieces.begin(), parameter.pieces.end());
        else
            parameters.push_back(parameter.llvm_type);
    }
    return FunctionType::get(abi.has_sret ? Type::getVoidTy(context_) : abi.result.llvm_type,
        parameters, abi.c_variadic);
}

Function *LlvmBackend::function_value_entry(FunctionId function, TypeId type)
{
    const auto &internal = function_abis_.at(function);
    const auto published = indirect_call_abi(type);
    if (internal.effect_context == published.effect_context)
        return functions_.at(function);
    const auto key = std::pair { function, type };
    if (const auto found = function_value_entries_.find(key);
        found != function_value_entries_.end())
        return found->second;

    // Internal handlers may need effect state even when the checked function
    // type is pure. Keep that implementation ABI behind the function-value ABI.
    auto *entry = Function::Create(abi_signature(published), GlobalValue::InternalLinkage,
        "ryo_callable_" + std::to_string(function) + "_" + std::to_string(type), module_);
    entry->setAttributes(published.attributes);
    function_value_entries_.emplace(key, entry);
    IRBuilder<> builder(BasicBlock::Create(context_, "entry", entry));
    auto argument = entry->arg_begin();
    std::vector<Value *> arguments;
    if (published.has_sret)
        arguments.push_back(&*argument++);
    if (internal.effect_context) {
        auto *pointer = PointerType::getUnqual(context_);
        auto *null = ConstantPointerNull::get(pointer);
        auto *status_type
            = StructType::get(Type::getInt1Ty(context_), pointer, Type::getInt1Ty(context_));
        auto *status = builder.CreateAlloca(status_type, nullptr, "effect.status");
        builder.CreateStore(Constant::getNullValue(status_type), status);
        arguments.insert(arguments.end(), { null, null, null, null, status });
    } else {
        // A function value may carry a wider effect bound than its implementation.
        std::advance(argument, 5);
    }
    while (argument != entry->arg_end())
        arguments.push_back(&*argument++);
    auto *call = builder.CreateCall(functions_.at(function), arguments);
    call->setAttributes(internal.attributes);
    if (call->getType()->isVoidTy())
        builder.CreateRetVoid();
    else
        builder.CreateRet(call);
    return entry;
}

Function *LlvmBackend::declare_function(const MirFunction &function)
{
    auto abi = function_abi(function);
    auto *signature = abi_signature(abi);
    auto *llvm_function = abi.external ? module_.getFunction(*function.external_symbol) : nullptr;
    bool incompatible = llvm_function != nullptr && llvm_function->getFunctionType() != signature;
    if (llvm_function != nullptr && !incompatible) {
        for (unsigned index = 0; index < signature->getNumParams(); ++index)
            if (llvm_function->getAttributes().getParamAttrs(index)
                != abi.attributes.getParamAttrs(index)) {
                incompatible = true;
                break;
            }
        incompatible
            |= llvm_function->getAttributes().getRetAttrs() != abi.attributes.getRetAttrs();
    }
    if (incompatible) {
        result_.diagnostics.emplace_back(DiagnosticPhase::Backend,
            "incompatible declarations of external symbol `" + *function.external_symbol + "`");
        return nullptr;
    }
    if (llvm_function == nullptr)
        llvm_function = Function::Create(signature,
            abi.external ? GlobalValue::ExternalLinkage : GlobalValue::InternalLinkage,
            abi.external ? *function.external_symbol : "ryo_fn_" + std::to_string(function.id),
            module_);
    llvm_function->setAttributes(
        AttributeList::get(context_, { llvm_function->getAttributes(), abi.attributes }));
    switch (function.inline_policy) {
    case InlinePolicy::Default:
        break;
    case InlinePolicy::Hint:
        llvm_function->addFnAttr(Attribute::InlineHint);
        break;
    case InlinePolicy::Always:
        llvm_function->addFnAttr(Attribute::AlwaysInline);
        break;
    case InlinePolicy::Never:
        llvm_function->addFnAttr(Attribute::NoInline);
        break;
    }
    if (program_.types.records[function.return_type].kind == HIRType::Kind::Never
        && !function.has_continuation && function.role != FunctionRole::Handler)
        llvm_function->addFnAttr(Attribute::NoReturn);
    function_abis_.emplace(function.id, std::move(abi));
    functions_.emplace(function.id, llvm_function);
    return llvm_function;
}

void LlvmBackend::declare_c_export(const MirFunction &function)
{
    auto native = function;
    native.inline_policy = InlinePolicy::Default;
    native.external_symbol = function.export_symbol;
    native.external_c_abi = true;
    native.return_type = function.logical_return_type.value_or(function.return_type);
    native.logical_return_type.reset();
    const auto abi = function_abi(native);
    const auto &internal = function_abis_.at(function.id);
    auto *wrapper = module_.getFunction(*function.export_symbol);
    if (module_.getNamedValue(*function.export_symbol)
        && (!wrapper || !wrapper->empty() || wrapper->getFunctionType() != abi_signature(abi))) {
        result_.diagnostics.emplace_back(DiagnosticPhase::Backend,
            "duplicate C export symbol `" + *function.export_symbol + "`");
        return;
    }
    if (wrapper) {
        bool incompatible = wrapper->getAttributes().getRetAttrs() != abi.attributes.getRetAttrs();
        for (unsigned index = 0; index < wrapper->arg_size(); ++index)
            incompatible |= wrapper->getAttributes().getParamAttrs(index)
                != abi.attributes.getParamAttrs(index);
        if (incompatible) {
            result_.diagnostics.emplace_back(DiagnosticPhase::Backend,
                "incompatible declarations of external symbol `" + *function.export_symbol + "`");
            return;
        }
    }
    if (!wrapper)
        wrapper = Function::Create(
            abi_signature(abi), GlobalValue::ExternalLinkage, *function.export_symbol, module_);
    wrapper->setAttributes(abi.attributes);
    c_exports_.emplace(function.id, wrapper);
    current_function_ = wrapper;
    builder_.SetInsertPoint(BasicBlock::Create(context_, "entry", wrapper));
    auto *pointer = PointerType::getUnqual(context_);
    auto *null = ConstantPointerNull::get(pointer);
    std::vector<Value *> arguments;
    Value *result_slot = nullptr;
    if (internal.has_sret) {
        result_slot = create_alloca(
            sret_storage_type(internal.result), internal.result.alignment, "callback.result");
        arguments.push_back(result_slot);
    }
    auto *status_type
        = StructType::get(Type::getInt1Ty(context_), pointer, Type::getInt1Ty(context_));
    AllocaInst *status = nullptr;
    if (internal.effect_context) {
        status = builder_.CreateAlloca(status_type);
        builder_.CreateStore(Constant::getNullValue(status_type), status);
        arguments.insert(arguments.end(), { null, null, null, null, status });
    }
    if (internal.caller_metadata)
        arguments.push_back(source_metadata(*function.export_symbol));
    unsigned physical = abi.has_sret ? 1 : 0;
    for (std::size_t index = 0; index < abi.parameters.size(); ++index) {
        const auto &parameter = abi.parameters[index];
        const auto &target = internal.parameters[index];
        Value *value;
        if (target.kind == ABIKind::Ignore) {
            ++physical;
            continue;
        }
        if (parameter.kind == ABIKind::ByVal || parameter.kind == ABIKind::Indirect) {
            value = builder_.CreateLoad(storage_type(parameter.type), wrapper->getArg(physical++));
        } else if (parameter.kind == ABIKind::Coerce) {
            if (target_abi_ == TargetABI::X86_64SysV && parameter.pieces.size() > 1) {
                value = UndefValue::get(parameter.llvm_type);
                for (unsigned part = 0; part < parameter.pieces.size(); ++part)
                    value = builder_.CreateInsertValue(value, wrapper->getArg(physical++), part);
            } else {
                value = wrapper->getArg(physical++);
            }
            value = abi_coerce(value, argument_type(parameter.type));
        } else {
            value = wrapper->getArg(physical++);
        }
        if (target.kind == ABIKind::ByVal) {
            auto *copy
                = create_alloca(storage_type(target.type), target.alignment, "callback.argument");
            builder_.CreateStore(coerce(value, storage_type(target.type)), copy);
            arguments.push_back(copy);
        } else {
            arguments.push_back(coerce(value, target.llvm_type));
        }
    }
    auto *call = builder_.CreateCall(functions_.at(function.id), arguments);
    call->setAttributes(internal.attributes);
    if (status) {
        auto *suspended = builder_.CreateLoad(
            Type::getInt1Ty(context_), builder_.CreateStructGEP(status_type, status, 0));
        auto *failed = BasicBlock::Create(context_, "callback.invalid-suspension", wrapper);
        auto *done = BasicBlock::Create(context_, "callback.return", wrapper);
        builder_.CreateCondBr(suspended, failed, done);
        builder_.SetInsertPoint(failed);
        builder_.CreateCall(module_.getFunction("ryo_rt_abort"));
        builder_.CreateUnreachable();
        builder_.SetInsertPoint(done);
    }
    if (semantic_type(native.return_type)->kind == HIRType::Kind::Never) {
        wrapper->addFnAttr(Attribute::NoReturn);
        builder_.CreateUnreachable();
        return;
    }
    Value *returned = internal.has_sret
        ? builder_.CreateLoad(sret_storage_type(internal.result), result_slot)
        : static_cast<Value *>(call);
    if (function.logical_return_type) {
        if (internal.result.kind == ABIKind::Coerce)
            returned = abi_coerce(returned, argument_type(function.return_type));
        const auto &layout = program_.error_results.at(function.return_type);
        auto *success = builder_.CreateICmpEQ(enum_tag(function.return_type, returned),
            builder_.getInt32(*variant_index(function.return_type, layout.success)));
        auto *done = BasicBlock::Create(context_, "callback.success", wrapper);
        auto *failed = BasicBlock::Create(context_, "callback.unhandled-error", wrapper);
        builder_.CreateCondBr(
            success, done, failed, MDBuilder(context_).createBranchWeights(2000, 1));
        builder_.SetInsertPoint(failed);
        builder_.CreateCall(module_.getFunction("ryo_rt_abort"));
        builder_.CreateUnreachable();
        builder_.SetInsertPoint(done);
        if (!is_unit_type(*semantic_type(native.return_type)))
            returned = builder_.CreateLoad(argument_type(native.return_type),
                enum_payload_address(function.return_type,
                    enum_address(function.return_type, returned), layout.success));
    }
    if (abi.has_sret) {
        builder_.CreateStore(
            coerce(returned, storage_type(native.return_type)), wrapper->getArg(0));
        builder_.CreateRetVoid();
    } else if (abi.result.llvm_type->isVoidTy()) {
        builder_.CreateRetVoid();
    } else {
        builder_.CreateRet(abi.result.kind == ABIKind::Coerce
                ? abi_coerce(returned, abi.result.llvm_type)
                : coerce(returned, abi.result.llvm_type));
    }
}

Function *LlvmBackend::declare_continuation(const MirFunction &function)
{
    auto *pointer = PointerType::getUnqual(context_);
    auto *signature = FunctionType::get(Type::getVoidTy(context_),
        { pointer, pointer, pointer, pointer, Type::getInt8Ty(context_) }, false);
    auto *callback = Function::Create(signature, GlobalValue::InternalLinkage,
        "ryo_continue_" + std::to_string(function.id), module_);
    continuation_functions_.emplace(function.id, callback);
    std::unordered_set<SlotId> live_slot_set;
    for (const auto &point : function.continuation_points)
        live_slot_set.insert(point.live_slots.begin(), point.live_slots.end());
    const auto add_cleanup_slot = [&](const std::optional<SlotId> &slot) {
        if (!slot || *slot >= function.slots.size())
            return;
        const auto &candidate = function.slots[*slot];
        const auto root
            = std::find_if(function.slots.begin(), function.slots.end(), [&](const MirSlot &item) {
                  return item.root_kind == candidate.root_kind
                      && item.root_declaration == candidate.root_declaration
                      && item.projections.empty();
              });
        if (root != function.slots.end() && root->root_kind != LocationRootKind::Global
            && root->root_kind != LocationRootKind::Indirect)
            live_slot_set.insert(root->id);
    };
    // The shared body also executes the initial invocation. Parameters and
    // closure captures are bound by the ABI entry before entering that body.
    for (const auto slot : function.parameter_slots)
        add_cleanup_slot(slot);
    for (const auto slot : function.captures)
        add_cleanup_slot(slot);
    for (const auto &cleanup : function.cleanups) {
        add_cleanup_slot(cleanup.pending);
        for (const auto slot : cleanup.arguments)
            add_cleanup_slot(slot);
    }
    add_cleanup_slot(function.unwind_target);
    add_cleanup_slot(function.unwind_result);
    add_cleanup_slot(function.unwind_result_size);
    std::vector<SlotId> live_slots(live_slot_set.begin(), live_slot_set.end());
    std::sort(live_slots.begin(), live_slots.end());
    continuation_frame_slots_.emplace(function.id, live_slots);
    std::vector<ValueId> live_values;
    for (const auto &point : function.continuation_points)
        live_values.insert(live_values.end(), point.live_values.begin(), point.live_values.end());
    std::sort(live_values.begin(), live_values.end());
    live_values.erase(std::unique(live_values.begin(), live_values.end()), live_values.end());
    continuation_frame_values_.emplace(function.id, live_values);
    std::size_t handles = 0;
    for (const auto &block : function.blocks)
        for (const auto &instruction : block.instructions)
            handles += instruction.opcode == MirOpcode::HandleBegin;
    const auto count
        = 6 + live_slots.size() + live_values.size() + 4 * handles + (program_.test_mode ? 1 : 0);
    continuation_frame_types_.emplace(
        function.id, ArrayType::get(pointer, static_cast<unsigned>(count)));
    return callback;
}

Value *LlvmBackend::constant(TypeId id, std::string_view text,
    const std::optional<BigInt> &integer_value,
    const std::optional<std::vector<std::uint64_t>> &floating_value)
{
    auto *type = value_type(id);
    if (type->isVoidTy() && mir_type(id) != nullptr && is_unit_type(*mir_type(id)))
        return Constant::getNullValue(argument_type(id));
    if (type->isIntegerTy(1))
        return ConstantInt::get(type, text == "true");
    if (type->isIntegerTy()) {
        assert(integer_value.has_value());
        const auto bits = type->getIntegerBitWidth();
        const auto words = integer_value->words(bits);
        return ConstantInt::get(context_, APInt(bits, ArrayRef<std::uint64_t>(words)));
    }
    if (type->isFloatingPointTy()) {
        if (!floating_value) {
            result_.diagnostics.emplace_back(
                DiagnosticPhase::Backend, "floating-point constant is missing its IEEE encoding");
            return UndefValue::get(type);
        }
        const auto bits = type->getPrimitiveSizeInBits().getFixedValue();
        const APInt encoding(bits, ArrayRef<std::uint64_t>(*floating_value));
        return ConstantFP::get(context_, APFloat(type->getFltSemantics(), encoding));
    }
    if (const auto *array = dyn_cast<ArrayType>(type);
        array && array->getElementType()->isIntegerTy(8)) {
        assert(array->getNumElements() == text.size());
        return ConstantDataArray::getString(context_, StringRef(text.data(), text.size()), false);
    }
    if (auto *structure = dyn_cast<StructType>(type);
        structure != nullptr && program_.types.is_byte_slice(id)) {
        // Ordinary byte slices do not include or guarantee a trailing NUL.
        // Keep the LLVM object exactly as large as the slice value.
        auto *data
            = ConstantDataArray::getString(context_, StringRef(text.data(), text.size()), false);
        // LLVM uniques constants by type and contents, including embedded NULs.
        auto [entry, inserted] = byte_literals_.try_emplace(data, nullptr);
        if (inserted) {
            entry->second = new GlobalVariable(
                module_, data->getType(), true, GlobalValue::PrivateLinkage, data, "ryo.bytes");
            entry->second->setUnnamedAddr(GlobalValue::UnnamedAddr::Global);
        }
        return ConstantStruct::get(structure, entry->second, builder_.getInt64(text.size()));
    }
    if (mir_type(id) != nullptr && mir_type(id)->kind == HIRType::Kind::Pointer) {
        auto *global = builder_.CreateGlobalString(StringRef(text.data(), text.size()), "ryo.cstr");
        const std::vector<Constant *> indices { ConstantInt::get(Type::getInt32Ty(context_), 0),
            ConstantInt::get(Type::getInt32Ty(context_), 0) };
        return ConstantExpr::getInBoundsGetElementPtr(global->getValueType(), global, indices);
    }
    return undef(type);
}

Value *LlvmBackend::value(ValueId id, TypeId fallback_type)
{
    if (const auto slot = value_slots_.find(id); slot != value_slots_.end())
        return builder_.CreateLoad(
            argument_type(fallback_type), slot->second, "continuation.value");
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
    if (found == slots_.end())
        return nullptr;
    return found->second;
}

std::optional<SlotId> LlvmBackend::root_slot(SlotId id) const
{
    if (current_mir_ == nullptr || id >= current_mir_->slots.size())
        return std::nullopt;
    const auto &slot = current_mir_->slots[id];
    const auto found = std::find_if(
        current_mir_->slots.begin(), current_mir_->slots.end(), [&](const MirSlot &candidate) {
            return candidate.root_kind == slot.root_kind
                && candidate.root_declaration == slot.root_declaration
                && candidate.projections.empty();
        });
    return found == current_mir_->slots.end() ? std::nullopt : std::optional<SlotId> { found->id };
}

Value *LlvmBackend::slot_address(SlotId id)
{
    if (current_mir_ == nullptr || id >= current_mir_->slots.size())
        return nullptr;
    const auto &slot = current_mir_->slots[id];
    const auto root = root_slot(id);
    if (!root.has_value())
        return nullptr;
    TypeId current_type = current_mir_->slots[*root].type;
    Value *address = slot.root_kind == LocationRootKind::Indirect && slot.pointer_value.has_value()
        ? value(*slot.pointer_value, value_type_ids_.at(*slot.pointer_value))
        : slot_pointer(*root);
    if (address == nullptr)
        return nullptr;
    for (const auto &projection : slot.projections) {
        const auto *record = semantic_type(current_type);
        if (projection.kind == LocationProjection::Kind::TupleElement) {
            auto *storage = storage_type(current_type);
            address = builder_.CreateStructGEP(storage, address,
                physical_index(record->id, projection.declaration), "tuple.element");
            current_type = record->arguments[projection.declaration].type_id();
            continue;
        }
        if (projection.kind == LocationProjection::Kind::Index) {
            if (record == nullptr
                || ((*record).kind != HIRType::Kind::Slice
                    && (*record).kind != HIRType::Kind::Array)
                || !projection.index.has_value() || (*record).arguments.size() != 1)
                return nullptr;
            const std::optional<TypeId> element = record->arguments.front().type_id();
            const auto index_type = value_type_ids_.find(*projection.index);
            if (!element.has_value() || index_type == value_type_ids_.end())
                return nullptr;
            if ((*record).kind == HIRType::Kind::Array) {
                auto *index_integer = typed_value(*projection.index, index_type->second);
                auto *length = ConstantInt::get(
                    IntegerType::get(context_, module_.getDataLayout().getPointerSizeInBits()),
                    concrete_integer(*record->array_length)->decimal(), 10);
                const auto comparison_bits
                    = std::max(cast<IntegerType>(index_integer->getType())->getBitWidth(),
                        cast<IntegerType>(length->getType())->getBitWidth());
                auto *comparison_type = IntegerType::get(context_, comparison_bits);
                auto *checked_index = builder_.CreateZExtOrTrunc(
                    index_integer, comparison_type, "array.index.checked");
                auto *checked_length
                    = builder_.CreateZExtOrTrunc(length, comparison_type, "array.length.checked");
                auto *in_bounds = builder_.CreateICmpULT(
                    checked_index, checked_length, "array.index.in_bounds");
                const auto *index_layout = layout_input(index_type->second);
                if (index_layout != nullptr && index_layout->scalar_signed.value_or(false))
                    in_bounds = builder_.CreateAnd(in_bounds,
                        builder_.CreateICmpSGE(index_integer,
                            ConstantInt::get(index_integer->getType(), 0),
                            "array.index.nonnegative"),
                        "array.index.valid");
                if (check_unsafe_) {
                    auto *access
                        = BasicBlock::Create(context_, "array.index.access", current_function_);
                    auto *failure
                        = BasicBlock::Create(context_, "array.index.panic", current_function_);
                    builder_.CreateCondBr(in_bounds, access, failure);
                    builder_.SetInsertPoint(failure);
                    emit_panic();
                    builder_.CreateUnreachable();
                    builder_.SetInsertPoint(access);
                } else {
                    builder_.CreateAssumption(in_bounds);
                }
                auto *index_value = builder_.CreateZExtOrTrunc(
                    index_integer, length->getType(), "array.index.offset");
                if (!is_zero_sized(*element))
                    address = builder_.CreateInBoundsGEP(storage_type(current_type), address,
                        { builder_.getInt32(0), index_value }, "array.index");
                current_type = *element;
                continue;
            }
            auto *data_address
                = builder_.CreateStructGEP(storage_type(current_type), address, 0, "slice.ptr");
            auto *length_address
                = builder_.CreateStructGEP(storage_type(current_type), address, 1, "slice.len");
            auto *length = builder_.CreateLoad(
                IntegerType::get(context_, module_.getDataLayout().getPointerSizeInBits()),
                length_address, "slice.length");
            auto *index_integer = typed_value(*projection.index, index_type->second);
            const auto comparison_bits
                = std::max(cast<IntegerType>(index_integer->getType())->getBitWidth(),
                    cast<IntegerType>(length->getType())->getBitWidth());
            auto *comparison_type = IntegerType::get(context_, comparison_bits);
            auto *checked_index
                = builder_.CreateZExtOrTrunc(index_integer, comparison_type, "slice.index.checked");
            auto *checked_length
                = builder_.CreateZExtOrTrunc(length, comparison_type, "slice.length.checked");
            auto *in_bounds
                = builder_.CreateICmpULT(checked_index, checked_length, "slice.index.in_bounds");
            const auto *index_layout = layout_input(index_type->second);
            if (index_layout != nullptr && index_layout->scalar_signed.value_or(false)) {
                auto *nonnegative = builder_.CreateICmpSGE(index_integer,
                    ConstantInt::get(index_integer->getType(), 0), "slice.index.nonnegative");
                in_bounds = builder_.CreateAnd(nonnegative, in_bounds, "slice.index.valid");
            }
            if (check_unsafe_) {
                auto *access
                    = BasicBlock::Create(context_, "slice.index.access", current_function_);
                auto *failure
                    = BasicBlock::Create(context_, "slice.index.panic", current_function_);
                builder_.CreateCondBr(in_bounds, access, failure);
                builder_.SetInsertPoint(failure);
                emit_panic();
                builder_.CreateUnreachable();
                builder_.SetInsertPoint(access);
            } else {
                builder_.CreateAssumption(in_bounds);
            }
            auto *data
                = builder_.CreateLoad(PointerType::getUnqual(context_), data_address, "slice.data");
            auto *index_value = builder_.CreateZExtOrTrunc(
                index_integer, length->getType(), "slice.index.offset");
            if (is_zero_sized(*element))
                address = data;
            else
                address = builder_.CreateInBoundsGEP(slot_value_type(MirSlot { .type = *element }),
                    data, index_value, "slice.index");
            current_type = *element;
        } else if (projection.kind == LocationProjection::Kind::Field) {
            if (!record || (!record->is_record() && record->kind != HIRType::Kind::Slice))
                return nullptr;
            // A pointer parameter need not have materialized its pointee's layout yet.
            auto *storage = storage_type(current_type);
            const auto field = field_index(current_type, projection.declaration);
            if (!field)
                return nullptr;
            if (!is_zero_sized(current_type))
                address = builder_.CreateStructGEP(storage, address, *field, "field.address");
            const auto *field_info = field_record(current_type, projection.declaration);
            if (field_info == nullptr)
                return nullptr;
            current_type = field_info->type;
        } else if (projection.kind == LocationProjection::Kind::EnumPayload) {
            if (record == nullptr || record->declaration_kind != TypeDecl::Kind::Enum)
                return nullptr;
            const auto *layout = enum_layout(current_type);
            if (layout == nullptr)
                return nullptr;
            const auto *variant = variant_record(current_type, projection.declaration);
            if (variant == nullptr || !variant->payload.has_value())
                return nullptr;
            address = enum_payload_address(current_type, address, projection.declaration);
            current_type = *variant->payload;
        }
    }
    return address;
}

Value *LlvmBackend::slot_value(SlotId id, TypeId type)
{
    if (current_mir_ == nullptr || id >= current_mir_->slots.size())
        return undef(argument_type(type));
    const auto &slot = current_mir_->slots[id];
    auto *address = slot_address(id);
    if (address == nullptr) {
        result_.diagnostics.emplace_back(
            DiagnosticPhase::Backend, "MIR slot address could not be lowered");
        return undef(argument_type(type));
    }
    if (is_zero_sized(type))
        return Constant::getNullValue(argument_type(type));
    auto *loaded = builder_.CreateLoad(slot_value_type(slot), address, "slot.value");
    const auto alignment = location_alignment(slot);
    const auto natural_alignment
        = module_.getDataLayout().getABITypeAlign(loaded->getType()).value();
    if (alignment != natural_alignment)
        loaded->setAlignment(Align(std::max<std::uint64_t>(1, alignment)));
    return coerce(loaded, argument_type(type));
}

void LlvmBackend::create_slots(const MirFunction &function)
{
    for (const auto &slot : function.slots) {
        if (slot.root_kind == LocationRootKind::Indirect || !slot.projections.empty())
            continue;
        if (slot.root_kind == LocationRootKind::Global) {
            slots_[slot.id] = globals_.at(slot.root_declaration);
            continue;
        }
        builder_.SetInsertPoint(
            &current_function_->getEntryBlock(), current_function_->getEntryBlock().begin());
        auto *slot_type = slot_value_type(slot);
        const auto natural_alignment = slot_type->isVoidTy()
            ? std::uint64_t { 1 }
            : module_.getDataLayout().getABITypeAlign(slot_type).value();
        const auto layout_alignment
            = language_layout(slot.type)
                  .transform([](const StorageLayout &layout) { return layout.alignment; })
                  .value_or(std::uint64_t { 1 });
        const auto alignment
            = slot.declared_alignment.value_or(std::max(natural_alignment, layout_alignment));
        slots_[slot.id] = create_alloca(
            slot_type, std::max<std::uint64_t>(1, alignment), "slot_" + std::to_string(slot.id));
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
    if (abi.effect_context) {
        builder_.CreateStore(&*argument++, effect_context_slot_);
        std::advance(argument, 4);
    }
    if (abi.caller_metadata)
        ++argument;
    if (abi.closure) {
        auto *environment = &*argument++;
        std::vector<Type *> fields;
        fields.reserve(function.captures.size());
        for (auto capture : function.captures)
            fields.push_back(slot_value_type(function.slots[capture]));
        auto *layout = StructType::get(context_, fields);
        for (size_t i = 0; i < function.captures.size(); ++i)
            slots_[function.captures[i]] = builder_.CreateStructGEP(layout, environment, i);
    }
    std::size_t parameter_index = 0;
    for (const auto slot_id : function.parameter_slots) {
        if (slot_id >= function.slots.size())
            break;
        auto *destination = slot_pointer(slot_id);
        const auto &parameter = abi.parameters[parameter_index];
        if (parameter.kind == ABIKind::Ignore) {
            if (destination != nullptr)
                builder_.CreateStore(
                    Constant::getNullValue(slot_value_type(function.slots[slot_id])), destination);
            ++parameter_index;
            continue;
        }
        if (argument == current_function_->arg_end())
            break;
        if (destination != nullptr) {
            if (parameter.kind == ABIKind::ByVal) {
                auto *loaded = builder_.CreateLoad(
                    storage_type(parameter.type), &*argument, "byval.parameter");
                auto *store = builder_.CreateStore(
                    coerce(loaded, slot_value_type(function.slots[slot_id])), destination);
                const auto alignment = location_alignment(function.slots[slot_id]);
                const auto natural_alignment
                    = module_.getDataLayout()
                          .getABITypeAlign(store->getValueOperand()->getType())
                          .value();
                if (alignment != natural_alignment)
                    store->setAlignment(Align(std::max<std::uint64_t>(1, alignment)));
            } else {
                auto *store = builder_.CreateStore(
                    coerce(&*argument, slot_value_type(function.slots[slot_id])), destination);
                const auto alignment = location_alignment(function.slots[slot_id]);
                const auto natural_alignment
                    = module_.getDataLayout()
                          .getABITypeAlign(store->getValueOperand()->getType())
                          .value();
                if (alignment != natural_alignment)
                    store->setAlignment(Align(std::max<std::uint64_t>(1, alignment)));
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
    if (const auto slot = value_slots_.find(*instruction.result); slot != value_slots_.end())
        builder_.CreateStore(coerce(result, argument_type(instruction.type)), slot->second);
    values_[*instruction.result] = result;
    value_type_ids_[*instruction.result] = instruction.type;
    propagate_length_fact(instruction);
}

void LlvmBackend::propagate_length_fact(const MirInstruction &instruction)
{
    if (!instruction.result.has_value())
        return;
    const auto result = *instruction.result;
    const auto known = [&](ValueId value) -> std::optional<std::uint64_t> {
        const auto found = known_lengths_.find(value);
        return found == known_lengths_.end() ? std::nullopt
                                             : std::optional<std::uint64_t> { found->second };
    };
    const auto integer = [&](ValueId value) -> std::optional<std::uint64_t> {
        const auto found = values_.find(value);
        if (found == values_.end())
            return std::nullopt;
        const auto *constant = dyn_cast<ConstantInt>(found->second);
        if (constant == nullptr || constant->getValue().getActiveBits() > 64)
            return std::nullopt;
        return constant->getZExtValue();
    };
    // Length facts stay attached to pure SSA slice constructions. Values read
    // from mutable slots deliberately do not inherit a fact.
    std::optional<std::uint64_t> length;
    if (instruction.opcode == MirOpcode::Constant && semantic_type(instruction.type) != nullptr
        && semantic_type(instruction.type)->kind == HIRType::Kind::Slice) {
        if (const auto found = values_.find(result); found != values_.end()) {
            if (auto *aggregate = dyn_cast<Constant>(found->second)) {
                if (auto *element = aggregate->getAggregateElement(1U))
                    if (auto *constant = dyn_cast<ConstantInt>(element))
                        length = constant->getZExtValue();
            }
        }
    } else if (instruction.opcode == MirOpcode::ArrayToSlice) {
        if (!instruction.operands.empty()) {
            const auto *source = semantic_type(value_type_ids_.at(instruction.operands.front()));
            if (source != nullptr && source->kind == HIRType::Kind::Pointer
                && !source->arguments.empty()) {
                const auto *array = semantic_type(source->arguments.front().type_id());
                if (array != nullptr && array->array_length.has_value())
                    if (const auto value = concrete_integer(*array->array_length);
                        value.has_value())
                        if (const auto count = value->to_uint64(); count.has_value())
                            length = *count;
            }
        }
    } else if (instruction.opcode == MirOpcode::SliceConstruct && instruction.operands.size() > 1) {
        length = integer(instruction.operands[1]);
    } else if (instruction.opcode == MirOpcode::SliceRange && !instruction.operands.empty()) {
        const auto source = known(instruction.operands.front());
        const auto start = instruction.operands.size() > 1 ? integer(instruction.operands[1])
                                                           : std::optional<std::uint64_t> { 0 };
        const auto end
            = instruction.operands.size() > 2 ? integer(instruction.operands[2]) : source;
        if (start && end && *end >= *start)
            length = *end - *start;
    }
    if (length)
        known_lengths_[result] = *length;
    else
        known_lengths_.erase(result);
}

Value *LlvmBackend::enum_payload_address(
    TypeId type, Value *object, std::optional<DeclarationId> variant)
{
    auto *enum_storage = storage_type(type);
    const auto *layout = enum_layout(type);
    if (layout == nullptr)
        return nullptr;
    auto *payload
        = builder_.CreateStructGEP(enum_storage, object, layout->payload_index, "enum.payload");
    if (layout->typed_payload) {
        if (!variant.has_value())
            return nullptr;
        const auto *record = semantic_type(type);
        if (record == nullptr)
            return nullptr;
        const auto found = std::ranges::find_if(record->variants,
            [&](const auto &candidate) { return candidate.declaration == *variant; });
        if (found == record->variants.end())
            return nullptr;
        const auto index = static_cast<unsigned>(std::distance(record->variants.begin(), found));
        return builder_.CreateStructGEP(layout->payload_storage, payload,
            layout->variant_fields.at(index), "enum.typed.payload");
    }
    auto *payload_array = builder_.CreateStructGEP(
        layout->payload_storage, payload, layout->payload_bytes_index, "enum.payload.bytes");
    return builder_.CreateInBoundsGEP(
        cast<ArrayType>(layout->payload_storage->getElementType(layout->payload_bytes_index)),
        payload_array, { builder_.getInt32(0), builder_.getInt32(0) }, "enum.payload.address");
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
    return layout == nullptr
        ? nullptr
        : builder_.CreateStructGEP(layout->storage, object, layout->tag_index, "enum.tag");
}

void LlvmBackend::emit_diagnostic_bytes(Value *data, Value *length)
{
    auto *start = builder_.GetInsertBlock();
    auto *copy = BasicBlock::Create(context_, "diagnostic.copy", current_function_);
    auto *flush = BasicBlock::Create(context_, "diagnostic.flush", current_function_);
    auto *advance = BasicBlock::Create(context_, "diagnostic.advance", current_function_);
    auto *done = BasicBlock::Create(context_, "diagnostic.copy.done", current_function_);
    auto *failed = builder_.CreateLoad(builder_.getInt1Ty(), diagnostic_failed_);
    builder_.CreateCondBr(builder_.CreateAnd(builder_.CreateICmpNE(length, builder_.getInt64(0)),
                              builder_.CreateNot(failed)),
        copy, done);

    builder_.SetInsertPoint(copy);
    auto *remaining = builder_.CreatePHI(builder_.getInt64Ty(), 2);
    auto *offset = builder_.CreatePHI(builder_.getInt64Ty(), 2);
    remaining->addIncoming(length, start);
    offset->addIncoming(builder_.getInt64(0), start);
    auto *position = builder_.CreateLoad(builder_.getInt64Ty(), diagnostic_position_);
    auto *available = builder_.CreateSub(builder_.getInt64(diagnostic_buffer_capacity), position);
    auto *count
        = builder_.CreateSelect(builder_.CreateICmpULT(remaining, available), remaining, available);
    auto *destination
        = builder_.CreateInBoundsGEP(builder_.getInt8Ty(), diagnostic_buffer_, position);
    auto *source = builder_.CreateInBoundsGEP(builder_.getInt8Ty(), data, offset);
    builder_.CreateMemCpy(destination, MaybeAlign(1), source, MaybeAlign(1), count);
    auto *next_position = builder_.CreateAdd(position, count);
    auto *next_remaining = builder_.CreateSub(remaining, count);
    auto *next_offset = builder_.CreateAdd(offset, count);
    builder_.CreateStore(next_position, diagnostic_position_);
    builder_.CreateCondBr(
        builder_.CreateICmpEQ(next_position, builder_.getInt64(diagnostic_buffer_capacity)), flush,
        advance);

    builder_.SetInsertPoint(flush);
    auto *written = builder_.CreateCall(module_.getFunction("ryo_rt_write"),
        { builder_.getInt64(1), diagnostic_buffer_, builder_.getInt64(diagnostic_buffer_capacity),
            ConstantPointerNull::get(PointerType::get(context_, 0)) });
    builder_.CreateStore(
        builder_.CreateICmpNE(written, builder_.getInt64(diagnostic_buffer_capacity)),
        diagnostic_failed_);
    builder_.CreateStore(builder_.getInt64(0), diagnostic_position_);
    builder_.CreateBr(advance);

    builder_.SetInsertPoint(advance);
    auto *can_continue
        = builder_.CreateAnd(builder_.CreateICmpNE(next_remaining, builder_.getInt64(0)),
            builder_.CreateNot(builder_.CreateLoad(builder_.getInt1Ty(), diagnostic_failed_)));
    builder_.CreateCondBr(can_continue, copy, done);
    remaining->addIncoming(next_remaining, advance);
    offset->addIncoming(next_offset, advance);
    builder_.SetInsertPoint(done);
}

void LlvmBackend::emit_diagnostic_text(std::string_view text)
{
    if (text.empty())
        return;
    auto *global
        = builder_.CreateGlobalString(StringRef(text.data(), text.size()), "diagnostic.text");
    auto *bytes = builder_.CreateInBoundsGEP(
        global->getValueType(), global, { builder_.getInt32(0), builder_.getInt32(0) });
    emit_diagnostic_bytes(bytes, builder_.getInt64(text.size()));
}

void LlvmBackend::emit_diagnostic_number(Value *number, bool signed_decimal, bool hexadecimal)
{
    auto *integer = number->getType()->isPointerTy()
        ? builder_.CreatePtrToInt(number, builder_.getInt64Ty())
        : builder_.CreateIntCast(number, builder_.getInt64Ty(), signed_decimal);
    auto *negative = signed_decimal ? builder_.CreateICmpSLT(integer, builder_.getInt64(0))
                                    : static_cast<Value *>(builder_.getFalse());
    auto *magnitude = signed_decimal
        ? builder_.CreateSelect(
              negative, builder_.CreateSub(builder_.getInt64(0), integer), integer)
        : integer;
    auto *array_type = ArrayType::get(builder_.getInt8Ty(), 32);
    IRBuilder<> entry_builder(
        &current_function_->getEntryBlock(), current_function_->getEntryBlock().begin());
    auto *buffer = entry_builder.CreateAlloca(array_type, nullptr, "diagnostic.digits");
    auto *position = entry_builder.CreateAlloca(builder_.getInt64Ty());
    auto *remaining = entry_builder.CreateAlloca(builder_.getInt64Ty());
    builder_.CreateStore(builder_.getInt64(32), position);
    builder_.CreateStore(magnitude, remaining);
    auto *loop = BasicBlock::Create(context_, "diagnostic.digit", current_function_);
    auto *finished = BasicBlock::Create(context_, "diagnostic.digits.done", current_function_);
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
    auto *next = builder_.CreateSub(
        builder_.CreateLoad(builder_.getInt64Ty(), position), builder_.getInt64(1));
    builder_.CreateStore(next, position);
    auto *address = builder_.CreateInBoundsGEP(array_type, buffer, { builder_.getInt64(0), next });
    builder_.CreateStore(builder_.CreateTrunc(ascii, builder_.getInt8Ty()), address);
    builder_.CreateStore(quotient, remaining);
    builder_.CreateCondBr(builder_.CreateICmpNE(quotient, builder_.getInt64(0)), loop, finished);
    builder_.SetInsertPoint(finished);
    if (signed_decimal) {
        auto *minus = BasicBlock::Create(context_, "diagnostic.minus", current_function_);
        auto *ready = BasicBlock::Create(context_, "diagnostic.number.ready", current_function_);
        builder_.CreateCondBr(negative, minus, ready);
        builder_.SetInsertPoint(minus);
        auto *offset = builder_.CreateSub(
            builder_.CreateLoad(builder_.getInt64Ty(), position), builder_.getInt64(1));
        builder_.CreateStore(offset, position);
        builder_.CreateStore(builder_.getInt8('-'),
            builder_.CreateInBoundsGEP(array_type, buffer, { builder_.getInt64(0), offset }));
        builder_.CreateBr(ready);
        builder_.SetInsertPoint(ready);
    }
    auto *begin = builder_.CreateLoad(builder_.getInt64Ty(), position);
    emit_diagnostic_bytes(
        builder_.CreateInBoundsGEP(array_type, buffer, { builder_.getInt64(0), begin }),
        builder_.CreateSub(builder_.getInt64(32), begin));
}

void LlvmBackend::emit_diagnostic_bytes(Value *value, bool nested)
{
    auto *bytes = builder_.CreateExtractValue(value, { 0 });
    auto *length = builder_.CreateExtractValue(value, { 1 });
    if (!nested) {
        emit_diagnostic_bytes(bytes, length);
        return;
    }
    emit_diagnostic_text("\"");
    auto *index = create_alloca(builder_.getInt64Ty(), 0, "diagnostic.index");
    auto *hex_type = ArrayType::get(builder_.getInt8Ty(), 2);
    IRBuilder<> entry_builder(
        &current_function_->getEntryBlock(), current_function_->getEntryBlock().begin());
    auto *hex_buffer = entry_builder.CreateAlloca(hex_type, nullptr, "diagnostic.bytes.hex");
    builder_.CreateStore(builder_.getInt64(0), index);
    auto *loop = BasicBlock::Create(context_, "diagnostic.bytes", current_function_);
    auto *body = BasicBlock::Create(context_, "diagnostic.bytes.byte", current_function_);
    auto *advance = BasicBlock::Create(context_, "diagnostic.bytes.advance", current_function_);
    auto *done = BasicBlock::Create(context_, "diagnostic.bytes.done", current_function_);
    builder_.CreateBr(loop);
    builder_.SetInsertPoint(loop);
    auto *offset = builder_.CreateLoad(builder_.getInt64Ty(), index);
    builder_.CreateCondBr(builder_.CreateICmpULT(offset, length), body, done);
    builder_.SetInsertPoint(body);
    auto *address = builder_.CreateInBoundsGEP(builder_.getInt8Ty(), bytes, offset);
    auto *byte = builder_.CreateLoad(builder_.getInt8Ty(), address);
    auto *ordinary = BasicBlock::Create(context_, "diagnostic.bytes.raw", current_function_);
    auto *printable = BasicBlock::Create(context_, "diagnostic.bytes.printable", current_function_);
    auto *escaped = BasicBlock::Create(context_, "diagnostic.bytes.hex", current_function_);
    auto *dispatch = builder_.CreateSwitch(byte, ordinary, 6);
    const std::pair<unsigned, std::string_view> escapes[] = { { '"', "\\\"" }, { '\\', "\\\\" },
        { '\n', "\\n" }, { '\r', "\\r" }, { '\t', "\\t" }, { 0, "\\0" } };
    for (const auto &[character, escaped] : escapes) {
        auto *case_block
            = BasicBlock::Create(context_, "diagnostic.bytes.escape", current_function_);
        dispatch->addCase(builder_.getInt8(character), case_block);
        builder_.SetInsertPoint(case_block);
        emit_diagnostic_text(escaped);
        builder_.CreateBr(advance);
    }
    builder_.SetInsertPoint(ordinary);
    auto *is_printable = builder_.CreateAnd(builder_.CreateICmpUGE(byte, builder_.getInt8(32)),
        builder_.CreateICmpULE(byte, builder_.getInt8(126)));
    builder_.CreateCondBr(is_printable, printable, escaped);
    builder_.SetInsertPoint(printable);
    emit_diagnostic_bytes(address, builder_.getInt64(1));
    builder_.CreateBr(advance);
    builder_.SetInsertPoint(escaped);
    const auto hex_digit = [&](Value *digit) {
        return builder_.CreateSelect(builder_.CreateICmpULT(digit, builder_.getInt8(10)),
            builder_.CreateAdd(digit, builder_.getInt8('0')),
            builder_.CreateAdd(digit, builder_.getInt8('a' - 10)));
    };
    auto *high = builder_.CreateLShr(byte, builder_.getInt8(4));
    auto *low = builder_.CreateAnd(byte, builder_.getInt8(0x0f));
    auto *high_address = builder_.CreateInBoundsGEP(
        hex_type, hex_buffer, { builder_.getInt32(0), builder_.getInt32(0) });
    auto *low_address = builder_.CreateInBoundsGEP(
        hex_type, hex_buffer, { builder_.getInt32(0), builder_.getInt32(1) });
    builder_.CreateStore(hex_digit(high), high_address);
    builder_.CreateStore(hex_digit(low), low_address);
    emit_diagnostic_text("\\x");
    emit_diagnostic_bytes(high_address, builder_.getInt64(2));
    builder_.CreateBr(advance);
    builder_.SetInsertPoint(advance);
    builder_.CreateStore(
        builder_.CreateAdd(builder_.CreateLoad(builder_.getInt64Ty(), index), builder_.getInt64(1)),
        index);
    builder_.CreateBr(loop);
    builder_.SetInsertPoint(done);
    emit_diagnostic_text("\"");
}

void LlvmBackend::emit_diagnostic_child(TypeId type, Value *value, bool nested)
{
    builder_.CreateCall(diagnostic_function(type, nested),
        { coerce(value, argument_type(type)), diagnostic_buffer_, diagnostic_position_,
            diagnostic_failed_ });
}

Function *LlvmBackend::diagnostic_function(TypeId type, bool nested)
{
    const auto key = (static_cast<std::uint64_t>(type) << 1) | nested;
    if (const auto found = diagnostic_functions_.find(key); found != diagnostic_functions_.end())
        return found->second;
    auto *signature = FunctionType::get(builder_.getVoidTy(),
        { argument_type(type), PointerType::getUnqual(context_), PointerType::getUnqual(context_),
            PointerType::getUnqual(context_) },
        false);
    auto *function = Function::Create(signature, GlobalValue::InternalLinkage,
        "ryo_print_" + std::to_string(type) + (nested ? "_nested" : ""), module_);
    diagnostic_functions_.emplace(key, function);
    IRBuilder<>::InsertPointGuard guard(builder_);
    auto *previous = current_function_;
    auto *previous_buffer = diagnostic_buffer_;
    auto *previous_position = diagnostic_position_;
    auto *previous_failed = diagnostic_failed_;
    current_function_ = function;
    builder_.SetCurrentDebugLocation(DebugLoc());
    builder_.SetInsertPoint(BasicBlock::Create(context_, "entry", function));
    auto argument = function->arg_begin();
    auto *data = &*argument++;
    diagnostic_buffer_ = &*argument++;
    diagnostic_position_ = &*argument++;
    diagnostic_failed_ = &*argument++;
    emit_diagnostic_value(type, data, nested);
    builder_.CreateRetVoid();
    current_function_ = previous;
    diagnostic_buffer_ = previous_buffer;
    diagnostic_position_ = previous_position;
    diagnostic_failed_ = previous_failed;
    return function;
}

void LlvmBackend::emit_diagnostic_value(TypeId type, Value *value, bool nested)
{
    const auto *record = mir_type(type);
    if (record == nullptr)
        return;
    const auto &expression = (*record);
    if (expression.kind == HIRType::Kind::Pointer) {
        emit_diagnostic_text("0x");
        emit_diagnostic_number(value, false, true);
        return;
    }
    if (expression.kind == HIRType::Kind::Tuple) {
        emit_diagnostic_text("(");
        for (std::size_t i = 0; i < expression.arguments.size(); ++i) {
            if (i)
                emit_diagnostic_text(", ");
            emit_diagnostic_child(expression.arguments[i].type_id(),
                builder_.CreateExtractValue(value, { physical_index(type, i) }), true);
        }
        if (expression.arguments.size() == 1)
            emit_diagnostic_text(",");
        emit_diagnostic_text(")");
        return;
    }
    if (expression.kind == HIRType::Kind::Array) {
        emit_diagnostic_text("[");
        const auto count = concrete_integer(*expression.array_length)->to_uint64().value();
        if (count != 0) {
            auto *storage = storage_type(type);
            auto *array = create_alloca(storage, 0, "diagnostic.array");
            builder_.CreateStore(value, array);
            auto *entry = builder_.GetInsertBlock();
            auto *loop = BasicBlock::Create(context_, "diagnostic.array.loop", current_function_);
            auto *separator
                = BasicBlock::Create(context_, "diagnostic.array.separator", current_function_);
            auto *element_block
                = BasicBlock::Create(context_, "diagnostic.array.element", current_function_);
            auto *done = BasicBlock::Create(context_, "diagnostic.array.done", current_function_);
            builder_.CreateBr(loop);
            builder_.SetInsertPoint(loop);
            auto *index = builder_.CreatePHI(builder_.getInt64Ty(), 2, "diagnostic.array.index");
            index->addIncoming(builder_.getInt64(0), entry);
            builder_.CreateCondBr(
                builder_.CreateICmpEQ(index, builder_.getInt64(0)), element_block, separator);
            builder_.SetInsertPoint(separator);
            emit_diagnostic_text(", ");
            builder_.CreateBr(element_block);
            builder_.SetInsertPoint(element_block);
            const auto element = expression.arguments.front().type_id();
            auto *item = builder_.CreateLoad(storage_type(element),
                builder_.CreateInBoundsGEP(storage, array, { builder_.getInt64(0), index }));
            emit_diagnostic_child(element, item, true);
            auto *next = builder_.CreateAdd(index, builder_.getInt64(1));
            auto *advance = builder_.GetInsertBlock();
            builder_.CreateCondBr(
                builder_.CreateICmpULT(next, builder_.getInt64(count)), loop, done);
            index->addIncoming(next, advance);
            builder_.SetInsertPoint(done);
        }
        emit_diagnostic_text("]");
        return;
    }
    if (program_.types.is_byte_slice(type)) {
        emit_diagnostic_bytes(value, nested);
        return;
    }
    if (expression.kind != HIRType::Kind::Named)
        return;
    if (record->underlying.has_value()) {
        emit_diagnostic_child(*record->underlying, value, nested);
        return;
    }
    if (const auto *input = layout_input(type); input != nullptr && input->scalar_floating) {
        const auto bits = input->scalar_bits.value_or(0);
        auto *scratch_type = ArrayType::get(builder_.getInt8Ty(), 128);
        auto *scratch = create_alloca(scratch_type, 0, "diagnostic.float.buffer");
        auto *destination = builder_.CreateInBoundsGEP(
            scratch_type, scratch, { builder_.getInt32(0), builder_.getInt32(0) });
        auto *length_type = builder_.getInt64Ty();
        Value *length = nullptr;
        if (bits == 128) {
            auto *integer = IntegerType::get(context_, 128);
            auto formatter = module_.getOrInsertFunction("ryo_rt_format_f128",
                FunctionType::get(
                    length_type, { integer, destination->getType(), length_type }, false));
            length = builder_.CreateCall(formatter,
                { builder_.CreateBitCast(value, integer), destination, builder_.getInt64(128) });
        } else {
            auto *format_type = argument_type(type);
            const auto name = bits == 32 ? "ryo_rt_format_f32" : "ryo_rt_format_f64";
            auto formatter = module_.getOrInsertFunction(name,
                FunctionType::get(
                    length_type, { format_type, destination->getType(), length_type }, false));
            length = builder_.CreateCall(formatter, { value, destination, builder_.getInt64(128) });
        }
        emit_diagnostic_bytes(destination, length);
        return;
    }
    if (const auto *input = layout_input(type); input != nullptr
        && (input->scalar_bits.has_value() || input->pointer_sized) && !input->scalar_boolean) {
        emit_diagnostic_number(value, input->scalar_signed.value_or(false), false);
        return;
    }
    if (const auto *input = layout_input(type); input != nullptr && input->scalar_boolean) {
        auto *yes = BasicBlock::Create(context_, "diagnostic.true", current_function_);
        auto *no = BasicBlock::Create(context_, "diagnostic.false", current_function_);
        auto *done = BasicBlock::Create(context_, "diagnostic.bool.done", current_function_);
        builder_.CreateCondBr(value, yes, no);
        builder_.SetInsertPoint(yes);
        emit_diagnostic_text("true");
        builder_.CreateBr(done);
        builder_.SetInsertPoint(no);
        emit_diagnostic_text("false");
        builder_.CreateBr(done);
        builder_.SetInsertPoint(done);
        return;
    }
    if (record->is_record()) {
        emit_diagnostic_text(expression.name + (record->is_newtype() ? "(" : "{"));
        auto *object = value;
        const bool aggregate_value = !object->getType()->isPointerTy();
        if (!aggregate_value) {
            object = value;
        }
        for (unsigned index = 0; index < record->fields.size(); ++index) {
            const auto &field = record->fields[index];
            const auto physical = field_index(type, field.declaration).value_or(index);
            if (index != 0)
                emit_diagnostic_text(", ");
            if (!record->is_newtype())
                emit_diagnostic_text(field.name + ": ");
            auto *field_value = aggregate_value
                ? builder_.CreateExtractValue(value, { physical })
                : builder_.CreateLoad(slot_value_type(MirSlot { .type = field.type }),
                      builder_.CreateStructGEP(storage_type(type), object, physical));
            if (!aggregate_value) {
                const auto alignment = field.declared_alignment.value_or(language_layout(field.type)
                        .transform([](const StorageLayout &layout) { return layout.alignment; })
                        .value_or(std::uint64_t { 1 }));
                const auto natural_alignment
                    = module_.getDataLayout().getABITypeAlign(field_value->getType()).value();
                if (alignment != natural_alignment)
                    cast<LoadInst>(field_value)
                        ->setAlignment(Align(std::max<std::uint64_t>(1, alignment)));
            }
            emit_diagnostic_child(field.type, coerce(field_value, argument_type(field.type)), true);
        }
        emit_diagnostic_text(record->is_newtype() ? ")" : "}");
        return;
    }
    if (record->declaration_kind == TypeDecl::Kind::Enum) {
        auto *object = enum_address(type, value);
        auto *tag = enum_tag(type, value);
        auto *done = BasicBlock::Create(context_, "diagnostic.enum.done", current_function_);
        auto *dispatch
            = builder_.CreateSwitch(tag, done, static_cast<unsigned>(record->variants.size()));
        for (unsigned index = 0; index < record->variants.size(); ++index) {
            const auto &variant = record->variants[index];
            auto *case_block
                = BasicBlock::Create(context_, "diagnostic.enum.variant", current_function_);
            const auto value = enum_variant_value(type, variant.declaration)
                                   .value_or(BigInt(static_cast<std::int64_t>(index)));
            const auto *layout = enum_layout(type);
            const auto bits = layout->tag_type->getIntegerBitWidth();
            dispatch->addCase(
                ConstantInt::get(context_, APInt(bits, ArrayRef<std::uint64_t>(value.words(bits)))),
                case_block);
            builder_.SetInsertPoint(case_block);
            emit_diagnostic_text(expression.name + "." + variant.name);
            if (variant.payload.has_value()) {
                emit_diagnostic_text("(");
                auto *address = enum_payload_address(type, object, variant.declaration);
                auto *payload = is_zero_sized(*variant.payload)
                    ? Constant::getNullValue(argument_type(*variant.payload))
                    : coerce(builder_.CreateLoad(storage_type(*variant.payload), address),
                          argument_type(*variant.payload));
                emit_diagnostic_child(*variant.payload, payload, true);
                emit_diagnostic_text(")");
            }
            builder_.CreateBr(done);
        }
        builder_.SetInsertPoint(done);
        return;
    }
    result_.diagnostics.emplace_back(DiagnosticPhase::Backend,
        "diagnostic formatting has no formatter for type `" + expression.name + "`");
}

StructType *LlvmBackend::diagnostic_metadata_type()
{
    return StructType::get(PointerType::getUnqual(context_), builder_.getInt64Ty());
}

Value *LlvmBackend::diagnostic_metadata(const MirInstruction &instruction)
{
    if (instruction.opcode == MirOpcode::Call && instruction.slots.size() == 1)
        return slot_pointer(instruction.slots.front());
    if (caller_metadata_ != nullptr)
        return caller_metadata_;
    return source_metadata(instruction.source_location);
}

Constant *LlvmBackend::source_metadata(const std::string &source)
{
    if (const auto found = source_metadata_.find(source); found != source_metadata_.end())
        return found->second;
    // Keep one byte pool and one slice table for the entire module. Offsets
    // stay stable while lowering discovers additional source locations.
    auto *entry = diagnostic_metadata_type();
    if (!source_table_) {
        source_text_ = new GlobalVariable(module_, builder_.getInt8Ty(), true,
            GlobalValue::PrivateLinkage, nullptr, "effect.location.text");
        source_table_ = new GlobalVariable(
            module_, entry, true, GlobalValue::PrivateLinkage, nullptr, "effect.location");
    }
    auto *text = ConstantExpr::getGetElementPtr(
        builder_.getInt8Ty(), source_text_, builder_.getInt64(source_bytes_.size()));
    source_bytes_.append(source).push_back('\0');
    auto *location = ConstantExpr::getGetElementPtr(
        entry, source_table_, builder_.getInt64(source_entries_.size()));
    source_entries_.push_back(
        ConstantStruct::get(entry, { text, builder_.getInt64(source.size()) }));
    source_metadata_.emplace(source, location);
    return location;
}

const std::string &LlvmBackend::source_location(SourceSpan span) const
{
    static const std::string empty;
    const auto found = program_.source_locations.find({ span.file_index, span.begin_offset });
    return found == program_.source_locations.end() ? empty : found->second.text;
}

AllocaInst *LlvmBackend::source_trace_frame(Function *function)
{
    auto [entry, inserted] = source_trace_frames_.try_emplace(function, nullptr);
    if (inserted) {
        auto *pointer = PointerType::getUnqual(context_);
        IRBuilder<> builder(&function->getEntryBlock(), function->getEntryBlock().begin());
        entry->second = builder.CreateAlloca(
            StructType::get(pointer, pointer, pointer), nullptr, "source.trace.frame");
    }
    return entry->second;
}

void LlvmBackend::trace_source_location(SourceSpan span)
{
    builder_.SetCurrentDebugLocation(DebugLoc());
    if (!program_.debug_info || current_mir_ == nullptr)
        return;
    switch (current_mir_->role) {
    case FunctionRole::Entry:
    case FunctionRole::EntryBody:
    case FunctionRole::TestEntry:
    case FunctionRole::TestBody:
        return;
    default:
        break;
    }
    const auto &source = source_location(span);
    if (source.empty())
        return;
    const auto &location = program_.source_locations.at({ span.file_index, span.begin_offset });
    auto *function = builder_.GetInsertBlock()->getParent();
    auto [file, inserted] = debug_files_.try_emplace(location.file, nullptr);
    if (inserted)
        file->second = debug_builder_->createFile(location.file, program_.source_directory);
    auto *scope = function->getSubprogram();
    if (scope == nullptr) {
        auto flags = DISubprogram::SPFlagDefinition;
        if (opt_level_ != OptLevel::O0)
            flags |= DISubprogram::SPFlagOptimized;
        scope = debug_builder_->createFunction(file->second, current_mir_->name,
            function->getName(), file->second, location.line,
            debug_builder_->createSubroutineType(debug_builder_->getOrCreateTypeArray({ })),
            location.line, DINode::FlagZero, flags);
        function->setSubprogram(scope);
    }
    DILocalScope *source_scope = scope;
    if (scope->getFile() != file->second)
        source_scope = debug_builder_->createLexicalBlockFile(scope, file->second);
    builder_.SetCurrentDebugLocation(
        DILocation::get(context_, location.line, location.column, source_scope));
    auto *frame = source_trace_frame(builder_.GetInsertBlock()->getParent());
    builder_.CreateStore(
        source_metadata(source), builder_.CreateStructGEP(frame->getAllocatedType(), frame, 1));
}

void LlvmBackend::instrument_source_traces()
{
    if (!program_.debug_info)
        return;
    auto *pointer = PointerType::getUnqual(context_);
    for (auto &function : module_) {
        if (function.isDeclaration())
            continue;
        auto *frame = source_trace_frame(&function);
        auto position = function.getEntryBlock().begin();
        while (position != function.getEntryBlock().end() && isa<AllocaInst>(*position))
            ++position;
        IRBuilder<> builder(&function.getEntryBlock(), position);
        builder.CreateStore(ConstantPointerNull::get(pointer),
            builder.CreateStructGEP(frame->getAllocatedType(), frame, 1));
        Value *address = ConstantPointerNull::get(pointer);
        if (!module_.getTargetTriple().isOSWindows()) {
            function.addFnAttr("frame-pointer", "all");
            function.setUWTableKind(UWTableKind::Default);
            auto *frame_address
                = Intrinsic::getOrInsertDeclaration(&module_, Intrinsic::frameaddress, { pointer });
            address = builder.CreateCall(frame_address, { builder.getInt32(0) });
        }
        builder.CreateStore(address, builder.CreateStructGEP(frame->getAllocatedType(), frame, 2));
        builder.CreateCall(module_.getFunction("ryo_rt_trace_enter"), { frame });
        for (auto &block : function)
            if (auto *returned = dyn_cast<ReturnInst>(block.getTerminator())) {
                IRBuilder<> exit(returned);
                exit.CreateCall(module_.getFunction("ryo_rt_trace_leave"), { frame });
            }
    }
}

void LlvmBackend::emit_panic()
{
    const auto &source = source_location(current_source_span_);
    if (source.empty()) {
        builder_.CreateCall(module_.getFunction("ryo_rt_abort"));
    } else {
        auto *location = builder_.CreateGlobalString(source, "panic.source.location");
        builder_.CreateCall(
            module_.getFunction("ryo_rt_abort_at"), { location, builder_.getInt64(source.size()) });
    }
}

void LlvmBackend::begin_diagnostic_output()
{
    diagnostic_buffer_
        = builder_.CreateAlloca(ArrayType::get(builder_.getInt8Ty(), diagnostic_buffer_capacity));
    diagnostic_position_ = create_alloca(builder_.getInt64Ty(), 0, "diagnostic.index");
    diagnostic_failed_ = builder_.CreateAlloca(builder_.getInt1Ty());
    builder_.CreateStore(builder_.getInt64(0), diagnostic_position_);
    builder_.CreateStore(builder_.getFalse(), diagnostic_failed_);
}

void LlvmBackend::finish_diagnostic_output()
{
    auto *flush = BasicBlock::Create(context_, "diagnostic.flush", current_function_);
    auto *done = BasicBlock::Create(context_, "diagnostic.done", current_function_);
    auto *length = builder_.CreateLoad(builder_.getInt64Ty(), diagnostic_position_);
    builder_.CreateCondBr(
        builder_.CreateNot(builder_.CreateLoad(builder_.getInt1Ty(), diagnostic_failed_)), flush,
        done);
    builder_.SetInsertPoint(flush);
    builder_.CreateCall(module_.getFunction("ryo_rt_write"),
        { builder_.getInt64(1), diagnostic_buffer_, length,
            ConstantPointerNull::get(PointerType::get(context_, 0)) });
    builder_.CreateBr(done);
    builder_.SetInsertPoint(done);
}

void LlvmBackend::lower_instruction(const MirInstruction &instruction)
{
    current_source_span_ = instruction.span;
    trace_source_location(instruction.span);
    Value *result = nullptr;
    const auto operand = [&](std::size_t index) -> Value * {
        const auto id = instruction.operands[index];
        return value(id, value_type_ids_.at(id));
    };
    switch (instruction.opcode) {
    case MirOpcode::Catch:
        llvm_unreachable("catch installations must be consumed by error lowering");
    case MirOpcode::CallerLocation:
        result = builder_.CreateLoad(diagnostic_metadata_type(), diagnostic_metadata(instruction));
        break;
    case MirOpcode::ErrorTraceStart: {
        const auto &source = source_location(instruction.span);
        auto *data = builder_.CreateGlobalString(source, "error.trace.location");
        builder_.CreateCall(module_.getFunction("ryo_rt_error_trace_start"),
            { data, builder_.getInt64(source.size()) });
        break;
    }
    case MirOpcode::ErrorTracePrint:
        builder_.CreateCall(module_.getFunction("ryo_rt_error_trace_write_stderr"));
        break;
    case MirOpcode::ErrorTraceClear:
        builder_.CreateCall(module_.getFunction("ryo_rt_error_trace_clear"));
        break;
    case MirOpcode::CleanupEnter: {
        const auto &cleanup
            = *std::find_if(current_mir_->cleanups.begin(), current_mir_->cleanups.end(),
                [&](const auto &item) { return item.pending == instruction.slots.front(); });
        if (effect_dispatch_context_type_ == nullptr || handle_context_slots_.empty())
            break;
        auto *pointer = PointerType::getUnqual(context_);
        auto *search = BasicBlock::Create(context_, "cleanup.context.search", current_function_);
        auto *inspect = BasicBlock::Create(context_, "cleanup.context.inspect", current_function_);
        auto *done = BasicBlock::Create(context_, "cleanup.context.ready", current_function_);
        builder_.CreateBr(search);
        builder_.SetInsertPoint(search);
        auto *context = builder_.CreateLoad(pointer, effect_context_slot_);
        builder_.CreateCondBr(
            builder_.CreateICmpEQ(context, ConstantPointerNull::get(pointer)), done, inspect);
        builder_.SetInsertPoint(inspect);
        auto *boundary = builder_.CreateLoad(
            pointer, builder_.CreateStructGEP(effect_dispatch_context_type_, context, 0));
        for (const auto &[scope, slot] : handle_context_slots_) {
            if (std::ranges::find(cleanup.handler_scopes, scope) != cleanup.handler_scopes.end())
                continue;
            auto *local = builder_.CreateLoad(pointer, slot);
            auto *matches = builder_.CreateAnd(
                builder_.CreateICmpNE(local, ConstantPointerNull::get(pointer)),
                builder_.CreateICmpEQ(boundary, local));
            auto *restore
                = BasicBlock::Create(context_, "cleanup.context.restore", current_function_);
            auto *next = BasicBlock::Create(context_, "cleanup.context.next", current_function_);
            builder_.CreateCondBr(matches, restore, next);
            builder_.SetInsertPoint(restore);
            builder_.CreateStore(builder_.CreateLoad(pointer, saved_effect_contexts_.at(scope)),
                effect_context_slot_);
            builder_.CreateBr(search);
            builder_.SetInsertPoint(next);
        }
        builder_.CreateBr(done);
        builder_.SetInsertPoint(done);
        break;
    }
    case MirOpcode::CleanupTest: {
        auto *pointer = PointerType::getUnqual(context_);
        auto *target = builder_.CreateLoad(pointer, slots_.at(*current_mir_->unwind_target));
        const auto &cleanup
            = *std::find_if(current_mir_->cleanups.begin(), current_mir_->cleanups.end(),
                [&](const auto &item) { return item.pending == instruction.slots.front(); });
        Value *exited = builder_.getTrue();
        for (const auto &[scope, slot] : handle_context_slots_) {
            if (std::ranges::find(cleanup.handler_scopes, scope) != cleanup.handler_scopes.end())
                continue;
            auto *boundary = builder_.CreateLoad(pointer, slot);
            auto *matches = builder_.CreateAnd(
                builder_.CreateICmpNE(boundary, ConstantPointerNull::get(pointer)),
                builder_.CreateICmpEQ(target, boundary));
            exited = builder_.CreateAnd(exited, builder_.CreateNot(matches));
        }
        result = builder_.CreateAnd(
            exited, builder_.CreateLoad(builder_.getInt1Ty(), slots_.at(cleanup.pending)));
        break;
    }
    case MirOpcode::Constant:
        if (instruction.constant
            && std::holds_alternative<MirUninitializedConstant>(*instruction.constant)) {
            auto *type = value_type(instruction.type);
            result = type->isVoidTy() ? Constant::getNullValue(argument_type(instruction.type))
                                      : UndefValue::get(type);
        } else {
            result = constant(instruction.type, instruction.text, instruction.integer_value,
                instruction.floating_value);
        }
        break;
    case MirOpcode::Null:
        result = Constant::getNullValue(value_type(instruction.type));
        break;
    case MirOpcode::Read:
        if (instruction.variant.has_value()) {
            const auto enum_type = current_mir_->slots[instruction.slots.front()].type;
            auto *source = slot_value(instruction.slots.front(), enum_type);
            auto *object = enum_address(enum_type, source);
            auto *payload = enum_payload_address(enum_type, object, instruction.variant);
            result = is_zero_sized(instruction.type)
                ? Constant::getNullValue(argument_type(instruction.type))
                : coerce(builder_.CreateLoad(storage_type(instruction.type), payload),
                      argument_type(instruction.type));
        } else {
            result = slot_value(instruction.slots.front(), instruction.type);
        }
        break;
    case MirOpcode::PropertyProjection: {
        if (!instruction.property_projection || instruction.operands.size() != 1) {
            result_.diagnostics.emplace_back(
                DiagnosticPhase::Backend, "invalid MIR property projection");
            break;
        }
        const auto property = *instruction.property_projection;
        if (property != HIRPropertyProjection::SliceLength
            && property != HIRPropertyProjection::SlicePointer) {
            result_.diagnostics.emplace_back(
                DiagnosticPhase::Backend, "unsupported MIR property projection");
            break;
        }
        if (property == HIRPropertyProjection::SliceLength) {
            const auto found = known_lengths_.find(instruction.operands.front());
            if (found != known_lengths_.end()) {
                result = ConstantInt::get(
                    IntegerType::get(context_, module_.getDataLayout().getPointerSizeInBits()),
                    found->second);
                break;
            }
        }
        result = builder_.CreateExtractValue(operand(0),
            property == HIRPropertyProjection::SlicePointer ? 0 : 1,
            property == HIRPropertyProjection::SlicePointer ? "slice.ptr" : "slice.len");
        break;
    }
    case MirOpcode::AddressOf:
        result = slot_address(instruction.slots.front());
        if (result == nullptr) {
            result_.diagnostics.emplace_back(
                DiagnosticPhase::Backend, "MIR address operation could not be lowered");
            result = UndefValue::get(PointerType::getUnqual(context_));
        }
        break;
    case MirOpcode::TypeSize:
    case MirOpcode::TypeAlignment: {
        const auto queried_type = instruction.type_operands.front();
        const auto layout = language_layout(queried_type);
        if (!layout) {
            result_.diagnostics.emplace_back(
                DiagnosticPhase::Backend, "verified type has no concrete storage layout");
            result = UndefValue::get(argument_type(instruction.type));
            break;
        }
        const auto layout_value
            = instruction.opcode == MirOpcode::TypeAlignment ? layout->alignment : layout->size;
        result = ConstantInt::get(cast<IntegerType>(argument_type(instruction.type)), layout_value);
        break;
    }
    case MirOpcode::Binary: {
        const auto left_type = value_type_ids_.at(instruction.operands[0]);
        const auto right_type = value_type_ids_.at(instruction.operands[1]);
        auto *left = operand(0);
        auto *right = operand(1);
        const auto *lhs = semantic_type(left_type);
        if (lhs && lhs->kind == HIRType::Kind::Pointer
            && (instruction.scalar_operator == ScalarOperator::Add
                || instruction.scalar_operator == ScalarOperator::Subtract)) {
            const auto &layout = language_layout(lhs->arguments.front().type_id());
            if (!layout) {
                result_.diagnostics.emplace_back(
                    DiagnosticPhase::Backend, "pointer offset has no concrete element layout");
                result = UndefValue::get(left->getType());
                break;
            }
            const auto index = program_.types.integer_type(right_type).value();
            auto *word = builder_.getIntPtrTy(module_.getDataLayout());
            const bool subtract = instruction.scalar_operator == ScalarOperator::Subtract;
            // Keep the full mathematical displacement until the checked address
            // is known to fit, including unsigned counts and the signed minimum.
            auto *width = check_unsafe_ ? builder_.getIntNTy(right->getType()->getIntegerBitWidth()
                                              + word->getBitWidth() + 1)
                                        : word;
            auto *count = builder_.CreateIntCast(right, width, index.is_signed);
            auto *bytes = builder_.CreateMul(count, ConstantInt::get(width, layout->size));
            if (subtract)
                bytes = builder_.CreateNeg(bytes);
            if (check_unsafe_) {
                auto *address = builder_.CreatePtrToInt(left, word);
                auto *sum = builder_.CreateAdd(builder_.CreateZExt(address, width), bytes);
                auto *limit = builder_.CreateZExt(ConstantInt::getAllOnesValue(word), width);
                auto *valid = builder_.CreateAnd(
                    builder_.CreateIsNotNull(left), builder_.CreateICmpULE(sum, limit));
                auto *ready = BasicBlock::Create(context_, "offset.ready", current_function_);
                auto *failure = BasicBlock::Create(context_, "offset.invalid", current_function_);
                builder_.CreateCondBr(valid, ready, failure);
                builder_.SetInsertPoint(failure);
                emit_panic();
                builder_.CreateUnreachable();
                builder_.SetInsertPoint(ready);
                bytes = builder_.CreateTrunc(bytes, word);
            }
            result = builder_.CreateInBoundsGEP(builder_.getInt8Ty(), left, bytes, "ptr.offset");
            break;
        }
        const bool floating = left->getType()->isFloatingPointTy();
        const bool signed_integer = lhs != nullptr && lhs->layout.has_value()
            && lhs->layout->scalar_signed.value_or(false);
        if (floating && left->getType()->isFP128Ty()
            && instruction.scalar_operator >= ScalarOperator::Add
            && instruction.scalar_operator <= ScalarOperator::Remainder) {
            const auto name = instruction.scalar_operator == ScalarOperator::Add ? "ryo_rt_f128_add"
                : instruction.scalar_operator == ScalarOperator::Subtract ? "ryo_rt_f128_subtract"
                : instruction.scalar_operator == ScalarOperator::Multiply ? "ryo_rt_f128_multiply"
                : instruction.scalar_operator == ScalarOperator::Divide   ? "ryo_rt_f128_divide"
                                                                          : "ryo_rt_f128_remainder";
            auto *bits = IntegerType::get(context_, 128);
            auto callee
                = module_.getOrInsertFunction(name, FunctionType::get(bits, { bits, bits }, false));
            auto *result_bits = builder_.CreateCall(callee,
                { builder_.CreateBitCast(left, bits), builder_.CreateBitCast(right, bits) });
            result = builder_.CreateBitCast(result_bits, left->getType());
        } else if (instruction.scalar_operator == ScalarOperator::Add)
            result = floating ? builder_.CreateFAdd(left, right) : builder_.CreateAdd(left, right);
        else if (instruction.scalar_operator == ScalarOperator::Subtract)
            result = floating ? builder_.CreateFSub(left, right) : builder_.CreateSub(left, right);
        else if (instruction.scalar_operator == ScalarOperator::Multiply)
            result = floating ? builder_.CreateFMul(left, right) : builder_.CreateMul(left, right);
        else if (instruction.scalar_operator == ScalarOperator::BitwiseAnd)
            result = builder_.CreateAnd(left, right);
        else if (instruction.scalar_operator == ScalarOperator::BitwiseOr)
            result = builder_.CreateOr(left, right);
        else if (instruction.scalar_operator == ScalarOperator::BitwiseXor)
            result = builder_.CreateXor(left, right);
        else if (instruction.scalar_operator == ScalarOperator::ShiftLeft
            || instruction.scalar_operator == ScalarOperator::ShiftRight) {
            const auto *count_type = semantic_type(right_type);
            const bool signed_count = count_type != nullptr && count_type->layout.has_value()
                && count_type->layout->scalar_signed.value_or(false);
            if (signed_count) {
                auto *failed = BasicBlock::Create(context_, "shift.negative", current_function_);
                auto *ready = BasicBlock::Create(context_, "shift.ready", current_function_);
                builder_.CreateCondBr(
                    builder_.CreateICmpSLT(right, ConstantInt::get(right->getType(), 0)), failed,
                    ready);
                builder_.SetInsertPoint(failed);
                emit_panic();
                builder_.CreateUnreachable();
                builder_.SetInsertPoint(ready);
            }
            const auto bits = left->getType()->getIntegerBitWidth();
            auto *wide = builder_.CreateICmpUGE(right, ConstantInt::get(right->getType(), bits));
            auto *count = builder_.CreateIntCast(right, left->getType(), false);
            auto *safe_count
                = builder_.CreateSelect(wide, ConstantInt::get(left->getType(), 0), count);
            if (instruction.scalar_operator == ScalarOperator::ShiftLeft) {
                result = builder_.CreateSelect(wide, ConstantInt::get(left->getType(), 0),
                    builder_.CreateShl(left, safe_count));
            } else if (signed_integer) {
                result = builder_.CreateSelect(wide,
                    builder_.CreateAShr(left, ConstantInt::get(left->getType(), bits - 1)),
                    builder_.CreateAShr(left, safe_count));
            } else {
                result = builder_.CreateSelect(wide, ConstantInt::get(left->getType(), 0),
                    builder_.CreateLShr(left, safe_count));
            }
        } else if (floating && instruction.scalar_operator == ScalarOperator::Divide) {
            result = builder_.CreateFDiv(left, right);
        } else if (floating && instruction.scalar_operator == ScalarOperator::Remainder) {
            result = builder_.CreateFRem(left, right);
        } else if (!floating
            && (instruction.scalar_operator == ScalarOperator::Divide
                || instruction.scalar_operator == ScalarOperator::Remainder)) {
            auto *failed = BasicBlock::Create(context_, "divide.zero", current_function_);
            auto *ready = BasicBlock::Create(context_, "divide.ready", current_function_);
            builder_.CreateCondBr(
                builder_.CreateICmpEQ(right, ConstantInt::get(right->getType(), 0)), failed, ready);
            builder_.SetInsertPoint(failed);
            emit_panic();
            builder_.CreateUnreachable();
            builder_.SetInsertPoint(ready);
            if (signed_integer) {
                auto *minimum = ConstantInt::get(
                    context_, APInt::getSignedMinValue(left->getType()->getIntegerBitWidth()));
                auto *overflow = builder_.CreateAnd(builder_.CreateICmpEQ(left, minimum),
                    builder_.CreateICmpEQ(right, ConstantInt::getSigned(right->getType(), -1)));
                auto *safe_divisor
                    = builder_.CreateSelect(overflow, ConstantInt::get(right->getType(), 1), right);
                auto *ordinary = instruction.scalar_operator == ScalarOperator::Divide
                    ? builder_.CreateSDiv(left, safe_divisor)
                    : builder_.CreateSRem(left, safe_divisor);
                result = builder_.CreateSelect(overflow,
                    instruction.scalar_operator == ScalarOperator::Divide
                        ? left
                        : static_cast<Value *>(ConstantInt::get(left->getType(), 0)),
                    ordinary);
            } else {
                result = instruction.scalar_operator == ScalarOperator::Divide
                    ? builder_.CreateUDiv(left, right)
                    : builder_.CreateURem(left, right);
            }
        } else if (instruction.scalar_operator == ScalarOperator::Equal
            || instruction.scalar_operator == ScalarOperator::NotEqual) {
            result = equal_value(left_type, left, right);
            if (instruction.scalar_operator == ScalarOperator::NotEqual)
                result = builder_.CreateNot(result);
        } else if (floating && left->getType()->isFP128Ty()
            && instruction.scalar_operator >= ScalarOperator::Less
            && instruction.scalar_operator <= ScalarOperator::GreaterEqual) {
            auto *bits = IntegerType::get(context_, 128);
            auto callee = module_.getOrInsertFunction("ryo_rt_f128_compare",
                FunctionType::get(builder_.getInt32Ty(), { bits, bits }, false));
            auto *order = builder_.CreateCall(callee,
                { builder_.CreateBitCast(left, bits), builder_.CreateBitCast(right, bits) });
            auto *ordered = builder_.CreateICmpNE(order, builder_.getInt32(2));
            if (instruction.scalar_operator == ScalarOperator::Less)
                result = builder_.CreateICmpSLT(order, builder_.getInt32(0));
            else if (instruction.scalar_operator == ScalarOperator::LessEqual)
                result = builder_.CreateICmpSLE(order, builder_.getInt32(0));
            else if (instruction.scalar_operator == ScalarOperator::Greater)
                result = builder_.CreateICmpSGT(order, builder_.getInt32(0));
            else
                result = builder_.CreateICmpSGE(order, builder_.getInt32(0));
            result = builder_.CreateAnd(ordered, result);
        } else if (instruction.scalar_operator == ScalarOperator::Less)
            result = floating    ? builder_.CreateFCmpOLT(left, right)
                : signed_integer ? builder_.CreateICmpSLT(left, right)
                                 : builder_.CreateICmpULT(left, right);
        else if (instruction.scalar_operator == ScalarOperator::LessEqual)
            result = floating    ? builder_.CreateFCmpOLE(left, right)
                : signed_integer ? builder_.CreateICmpSLE(left, right)
                                 : builder_.CreateICmpULE(left, right);
        else if (instruction.scalar_operator == ScalarOperator::Greater)
            result = floating    ? builder_.CreateFCmpOGT(left, right)
                : signed_integer ? builder_.CreateICmpSGT(left, right)
                                 : builder_.CreateICmpUGT(left, right);
        else if (instruction.scalar_operator == ScalarOperator::GreaterEqual)
            result = floating    ? builder_.CreateFCmpOGE(left, right)
                : signed_integer ? builder_.CreateICmpSGE(left, right)
                                 : builder_.CreateICmpUGE(left, right);
    }
        if (result == nullptr)
            result = undef(argument_type(instruction.type));
        break;
    case MirOpcode::Unary:
        if (instruction.scalar_operator == ScalarOperator::Negate) {
            auto *input = operand(0);
            if (input->getType()->isFP128Ty()) {
                auto *bits = IntegerType::get(context_, 128);
                auto *sign = ConstantInt::get(bits, APInt::getSignMask(128));
                result = builder_.CreateBitCast(
                    builder_.CreateXor(builder_.CreateBitCast(input, bits), sign),
                    input->getType());
            } else {
                result = input->getType()->isFloatingPointTy() ? builder_.CreateFNeg(input)
                                                               : builder_.CreateNeg(input);
            }
        } else if (instruction.scalar_operator == ScalarOperator::LogicalNot
            || instruction.scalar_operator == ScalarOperator::BitwiseNot)
            result = builder_.CreateNot(operand(0));
        else
            result = operand(0);
        break;
    case MirOpcode::AlignCast: {
        auto *input = operand(0);
        const auto *target_semantic = semantic_type(instruction.type);
        std::uint64_t required = 0;
        if (target_semantic != nullptr && target_semantic->kind == HIRType::Kind::Pointer
            && target_semantic->arguments.size() == 1) {
            if (const auto layout = language_layout(target_semantic->arguments.front().type_id());
                layout && layout->size != 0)
                required = layout->alignment;
        }
        if (check_unsafe_ && required != 0) {
            auto *integer = builder_.CreatePtrToInt(input,
                IntegerType::get(context_, module_.getDataLayout().getPointerSizeInBits()),
                "align.cast.address");
            auto *mask = ConstantInt::get(integer->getType(), required - 1);
            auto *aligned = builder_.CreateICmpEQ(builder_.CreateAnd(integer, mask),
                ConstantInt::get(integer->getType(), 0), "align.cast.valid");
            auto *is_null = builder_.CreateICmpEQ(
                input, ConstantPointerNull::get(PointerType::get(context_, 0)), "align.cast.null");
            auto *valid = builder_.CreateOr(is_null, aligned, "align.cast.accept");
            auto *access = BasicBlock::Create(context_, "align.cast.access", current_function_);
            auto *failure = BasicBlock::Create(context_, "align.cast.panic", current_function_);
            builder_.CreateCondBr(valid, access, failure);
            builder_.SetInsertPoint(failure);
            emit_panic();
            builder_.CreateUnreachable();
            builder_.SetInsertPoint(access);
        }
        result = input;
        break;
    }
    case MirOpcode::Convert: {
        const auto *source = semantic_type(value_type_ids_.at(instruction.operands[0]));
        auto *input = operand(0);
        auto *target = argument_type(instruction.type);
        if (source && source->kind == HIRType::Kind::Pointer && target->isIntegerTy()) {
            result = builder_.CreatePtrToInt(input, target, "ptr.address");
        } else if (source != nullptr && source->declaration_kind == TypeDecl::Kind::Enum
            && source->enum_underlying.has_value() && input->getType()->isStructTy()
            && target->isIntegerTy()) {
            auto *tag = enum_tag(value_type_ids_.at(instruction.operands[0]), input);
            result = builder_.CreateIntCast(tag, target,
                semantic_type(*source->enum_underlying)->layout->scalar_signed.value_or(false));
        } else if (input->getType()->isIntegerTy() && target->isIntegerTy()) {
            if (source != nullptr && source->layout.has_value() && source->layout->scalar_boolean)
                result = builder_.CreateZExtOrTrunc(input, target);
            else
                result = builder_.CreateIntCast(input, target,
                    source != nullptr && source->layout.has_value()
                        && source->layout->scalar_signed.value_or(false));
        } else if (input->getType()->isIntegerTy() && target->isFP128Ty()) {
            const bool is_signed = source != nullptr && source->layout.has_value()
                && source->layout->scalar_signed.value_or(false);
            auto *i64 = IntegerType::get(context_, 64);
            auto *bits = IntegerType::get(context_, 128);
            auto *integer = builder_.CreateIntCast(input, i64, is_signed);
            auto callee = module_.getOrInsertFunction(
                is_signed ? "ryo_rt_f128_from_i64" : "ryo_rt_f128_from_u64",
                FunctionType::get(bits, { i64 }, false));
            result = builder_.CreateBitCast(builder_.CreateCall(callee, { integer }), target);
        } else if (input->getType()->isIntegerTy() && target->isFloatingPointTy()) {
            const bool is_signed = source != nullptr && source->layout.has_value()
                && source->layout->scalar_signed.value_or(false);
            result = is_signed ? builder_.CreateSIToFP(input, target)
                               : builder_.CreateUIToFP(input, target);
        } else if (input->getType()->isFloatingPointTy() && target->isFP128Ty()) {
            auto *bits = IntegerType::get(context_, 128);
            const bool is_single = input->getType()->isFloatTy();
            auto callee = module_.getOrInsertFunction(
                is_single ? "ryo_rt_f128_from_f32" : "ryo_rt_f128_from_f64",
                FunctionType::get(bits, { input->getType() }, false));
            result = builder_.CreateBitCast(builder_.CreateCall(callee, { input }), target);
        } else if (input->getType()->isFP128Ty() && target->isFloatingPointTy()) {
            auto *bits = IntegerType::get(context_, 128);
            auto callee = module_.getOrInsertFunction(
                target->isFloatTy() ? "ryo_rt_f128_to_f32" : "ryo_rt_f128_to_f64",
                FunctionType::get(target, { bits }, false));
            result = builder_.CreateCall(callee, { builder_.CreateBitCast(input, bits) });
        } else if (input->getType()->isFP128Ty() && target->isIntegerTy()) {
            const auto *target_type = semantic_type(instruction.type);
            const auto *layout
                = target_type != nullptr && target_type->layout ? &*target_type->layout : nullptr;
            if (layout == nullptr || !layout->scalar_bits || !layout->scalar_signed) {
                result_.diagnostics.emplace_back(DiagnosticPhase::Backend,
                    "binary128-to-integer conversion has no scalar target layout");
                result = UndefValue::get(target);
                break;
            }
            const auto bits = layout->pointer_sized ? module_.getDataLayout().getPointerSizeInBits()
                                                    : *layout->scalar_bits;
            auto *raw = IntegerType::get(context_, 128);
            auto *i32 = IntegerType::get(context_, 32);
            auto *i8 = IntegerType::get(context_, 8);
            auto callee = module_.getOrInsertFunction("ryo_rt_f128_to_integer",
                FunctionType::get(IntegerType::get(context_, 64), { raw, i32, i8 }, false));
            auto *converted = builder_.CreateCall(callee,
                { builder_.CreateBitCast(input, raw), ConstantInt::get(i32, bits),
                    ConstantInt::get(i8, *layout->scalar_signed ? 1 : 0) });
            result = builder_.CreateIntCast(converted, target, *layout->scalar_signed);
        } else if (input->getType()->isFloatingPointTy() && target->isFloatingPointTy()) {
            result = builder_.CreateFPCast(input, target);
        } else if (input->getType()->isFloatingPointTy() && target->isIntegerTy()) {
            const auto *target_type = semantic_type(instruction.type);
            const auto *layout
                = target_type != nullptr && target_type->layout ? &*target_type->layout : nullptr;
            if (layout == nullptr || !layout->scalar_bits || !layout->scalar_signed) {
                result_.diagnostics.emplace_back(DiagnosticPhase::Backend,
                    "float-to-integer conversion has no scalar target layout");
                result = UndefValue::get(target);
                break;
            }
            const auto bits = layout->pointer_sized ? module_.getDataLayout().getPointerSizeInBits()
                                                    : *layout->scalar_bits;
            const bool is_signed = *layout->scalar_signed;
            auto *truncated = builder_.CreateUnaryIntrinsic(
                Intrinsic::trunc, input, nullptr, "float.to.integer.truncated");
            auto *lower = ConstantFP::get(
                input->getType(), is_signed ? -std::ldexp(1.0, static_cast<int>(bits - 1)) : -1.0);
            auto *upper = ConstantFP::get(
                input->getType(), std::ldexp(1.0, static_cast<int>(is_signed ? bits - 1 : bits)));
            auto *in_range = builder_.CreateFCmpORD(input, input);
            in_range = builder_.CreateAnd(in_range,
                is_signed ? builder_.CreateFCmpOGE(truncated, lower)
                          : builder_.CreateFCmpOGT(truncated, lower));
            in_range = builder_.CreateAnd(in_range, builder_.CreateFCmpOLT(truncated, upper));
            auto *convert
                = BasicBlock::Create(context_, "float.to.integer.convert", current_function_);
            auto *failed
                = BasicBlock::Create(context_, "float.to.integer.panic", current_function_);
            auto *done = BasicBlock::Create(context_, "float.to.integer.done", current_function_);
            builder_.CreateCondBr(in_range, convert, failed);
            builder_.SetInsertPoint(failed);
            emit_panic();
            builder_.CreateUnreachable();
            builder_.SetInsertPoint(convert);
            auto *converted = is_signed ? builder_.CreateFPToSI(truncated, target)
                                        : builder_.CreateFPToUI(truncated, target);
            builder_.CreateBr(done);
            builder_.SetInsertPoint(done);
            auto *value = builder_.CreatePHI(target, 1, "float.to.integer.value");
            value->addIncoming(converted, convert);
            result = value;
        } else {
            result = coerce(input, target);
        }
        break;
    }
    case MirOpcode::SliceRange: {
        auto *source = operand(0);
        auto *pointer = builder_.CreateExtractValue(source, { 0 }, "range.data");
        auto *length = builder_.CreateExtractValue(source, { 1 }, "range.length");
        auto *start = operand(1);
        auto *end = instruction.operands.size() == 3 ? operand(2) : length;
        const auto width = std::max({ cast<IntegerType>(start->getType())->getBitWidth(),
            cast<IntegerType>(end->getType())->getBitWidth(),
            cast<IntegerType>(length->getType())->getBitWidth() });
        auto *comparison_type = IntegerType::get(context_, width);
        auto *checked_start = builder_.CreateZExtOrTrunc(start, comparison_type);
        auto *checked_end = builder_.CreateZExtOrTrunc(end, comparison_type);
        auto *checked_length = builder_.CreateZExtOrTrunc(length, comparison_type);
        auto *valid = builder_.CreateAnd(builder_.CreateICmpULE(checked_start, checked_end),
            builder_.CreateICmpULE(checked_end, checked_length), "range.valid");
        for (std::size_t i = 1; i < instruction.operands.size(); ++i) {
            const auto *type = semantic_type(value_type_ids_.at(instruction.operands[i]));
            if (type->layout->scalar_signed == true)
                valid = builder_.CreateAnd(valid,
                    builder_.CreateICmpSGE(operand(i), ConstantInt::get(operand(i)->getType(), 0)));
        }
        if (check_unsafe_) {
            auto *access = BasicBlock::Create(context_, "range.checked", current_function_);
            auto *failure = BasicBlock::Create(context_, "range.invalid", current_function_);
            builder_.CreateCondBr(valid, access, failure);
            builder_.SetInsertPoint(failure);
            emit_panic();
            builder_.CreateUnreachable();
            builder_.SetInsertPoint(access);
        } else {
            builder_.CreateAssumption(valid);
        }
        auto *offset = builder_.CreateZExtOrTrunc(start, length->getType());
        auto *limit = builder_.CreateZExtOrTrunc(end, length->getType());
        const auto *slice = semantic_type(instruction.type);
        // Non-inbounds GEP also supports nil empty views and zero-sized elements.
        pointer = builder_.CreateGEP(
            storage_type(slice->arguments.front().type_id()), pointer, offset, "range.pointer");
        Value *value = UndefValue::get(argument_type(instruction.type));
        value = builder_.CreateInsertValue(value, pointer, { 0 });
        result = builder_.CreateInsertValue(value, builder_.CreateSub(limit, offset), { 1 });
        break;
    }
    case MirOpcode::SliceConstruct: {
        auto *slice = cast<StructType>(argument_type(instruction.type));
        Value *value = UndefValue::get(slice);
        value = builder_.CreateInsertValue(value, operand(0), { 0 });
        result = builder_.CreateInsertValue(value, operand(1), { 1 });
        break;
    }
    case MirOpcode::ArrayToSlice: {
        const auto *source = semantic_type(value_type_ids_.at(instruction.operands[0]));
        const auto *target = semantic_type(instruction.type);
        if (source == nullptr || target == nullptr || source->kind != HIRType::Kind::Pointer
            || source->arguments.size() != 1 || target->kind != HIRType::Kind::Slice
            || target->arguments.size() != 1) {
            result_.diagnostics.emplace_back(
                DiagnosticPhase::Backend, "invalid array-to-slice MIR operation");
            result = UndefValue::get(argument_type(instruction.type));
            break;
        }
        const auto *array = semantic_type(source->arguments.front().type_id());
        if (array == nullptr || array->kind != HIRType::Kind::Array || array->arguments.size() != 1
            || !array->array_length.has_value()) {
            result_.diagnostics.emplace_back(
                DiagnosticPhase::Backend, "array-to-slice source is not a fixed array");
            result = UndefValue::get(argument_type(instruction.type));
            break;
        }
        auto *slice = cast<StructType>(argument_type(instruction.type));
        Value *pointer = operand(0);
        const auto array_length = concrete_integer(*array->array_length);
        if (!array_length.has_value()) {
            result_.diagnostics.emplace_back(
                DiagnosticPhase::Backend, "array-to-slice source has a symbolic length");
            result = UndefValue::get(argument_type(instruction.type));
            break;
        }
        if (!array_length->is_zero())
            pointer = builder_.CreateInBoundsGEP(storage_type(source->arguments.front().type_id()),
                pointer, { builder_.getInt32(0), builder_.getInt32(0) }, "array.slice.data");
        else
            pointer = ConstantPointerNull::get(PointerType::getUnqual(context_));
        Value *value = UndefValue::get(slice);
        value = builder_.CreateInsertValue(value, pointer, { 0 });
        const auto length = array_length->to_uint64().value();
        auto *usize = IntegerType::get(context_, module_.getDataLayout().getPointerSizeInBits());
        result = builder_.CreateInsertValue(value, ConstantInt::get(usize, length), { 1 });
        break;
    }
    case MirOpcode::FunctionAddress: {
        if (semantic_type(instruction.type)->kind == HIRType::Kind::Function) {
            auto *pointer = PointerType::getUnqual(context_);
            Value *env = ConstantPointerNull::get(pointer);
            if (!instruction.slots.empty()) {
                std::vector<Type *> fields;
                fields.reserve(instruction.slots.size());
                for (auto capture : instruction.slots)
                    fields.push_back(slot_value_type(current_mir_->slots[capture]));
                auto *layout = StructType::get(context_, fields);
                env = create_alloca(layout, 0, "closure.environment");
                for (size_t i = 0; i < instruction.slots.size(); ++i) {
                    auto *snapshot
                        = builder_.CreateLoad(fields[i], slot_pointer(instruction.slots[i]));
                    builder_.CreateStore(snapshot, builder_.CreateStructGEP(layout, env, i));
                }
            }
            result = PoisonValue::get(storage_type(instruction.type));
            result = builder_.CreateInsertValue(
                result, function_value_entry(*instruction.callee, instruction.type), { 0 });
            result = builder_.CreateInsertValue(result, env, { 1 });
        } else
            result = c_exports_.contains(*instruction.callee) ? c_exports_.at(*instruction.callee)
                                                              : functions_.at(*instruction.callee);
        break;
    }
    case MirOpcode::IndirectCall:
    case MirOpcode::Call: {
        const bool indirect = instruction.opcode == MirOpcode::IndirectCall;
        const auto abi = indirect
            ? indirect_call_abi(value_type_ids_.at(instruction.operands.front()))
            : function_abis_.at(*instruction.callee);
        Value *callee = indirect ? operand(0) : functions_.at(*instruction.callee);
        Value *environment = nullptr;
        if (abi.closure) {
            if (indirect) {
                environment = builder_.CreateExtractValue(callee, { 1 });
                callee = builder_.CreateExtractValue(callee, { 0 });
            } else if (instruction.closure_value) {
                auto closure = typed_value(
                    *instruction.closure_value, value_type_ids_.at(*instruction.closure_value));
                environment = builder_.CreateExtractValue(closure, { 1 });
            }
        }
        const std::size_t first = indirect || instruction.closure_value.has_value() ? 1 : 0;
        auto *pointer = PointerType::getUnqual(context_);
        std::vector<Value *> arguments;
        if (abi.effect_context) {
            auto *null_pointer = ConstantPointerNull::get(pointer);
            arguments = { (effect_context_slot_ ? static_cast<Value *>(builder_.CreateLoad(
                                                      pointer, effect_context_slot_))
                                                : null_pointer),
                null_pointer, null_pointer, null_pointer, suspension_status_ };
            if (const auto point = current_points_.find(instruction.id);
                point != current_points_.end()) {
                arguments[2] = continuation_functions_.at(current_mir_->id);
                arguments[3] = continuation_site(*point->second);
            }
        }
        if (abi.caller_metadata)
            arguments.push_back(diagnostic_metadata(instruction));
        if (abi.closure) {
            auto *pointer_type = PointerType::getUnqual(context_);
            arguments.push_back(environment ? environment : ConstantPointerNull::get(pointer_type));
        }
        Value *sret_slot = nullptr;
        if (abi.has_sret) {
            sret_slot
                = create_alloca(sret_storage_type(abi.result), abi.result.alignment, "sret.result");
            arguments.insert(arguments.begin(), sret_slot);
        }
        for (std::size_t index = 0; index + first < instruction.operands.size(); ++index) {
            if (index < abi.parameters.size()) {
                const auto &parameter = abi.parameters[index];
                if (parameter.kind == ABIKind::Ignore)
                    continue;
                auto *argument = typed_value(instruction.operands[index + first], parameter.type);
                if (parameter.kind == ABIKind::Coerce) {
                    argument = abi_coerce(argument, parameter.llvm_type);
                    if (target_abi_ == TargetABI::X86_64SysV && parameter.pieces.size() > 1) {
                        for (unsigned part = 0; part < parameter.pieces.size(); ++part)
                            arguments.push_back(builder_.CreateExtractValue(argument, part));
                    } else {
                        arguments.push_back(argument);
                    }
                } else if (parameter.kind == ABIKind::ByVal
                    || parameter.kind == ABIKind::Indirect) {
                    auto *temporary = create_alloca(
                        storage_type(parameter.type), parameter.alignment, "byval.argument");
                    builder_.CreateStore(coerce(argument, storage_type(parameter.type)), temporary);
                    arguments.push_back(temporary);
                } else {
                    arguments.push_back(coerce(argument, parameter.llvm_type));
                }
            } else {
                const auto type = value_type_ids_.at(instruction.operands[index + first]);
                auto *argument = typed_value(instruction.operands[index + first], type);
                arguments.push_back(argument);
            }
        }
        auto *call = builder_.CreateCall(abi_signature(abi), callee, arguments);
        call->setAttributes(abi.attributes);
        if (!abi.external && current_points_.contains(instruction.id)) {
            auto *status_type
                = StructType::get(Type::getInt1Ty(context_), pointer, Type::getInt1Ty(context_));
            auto *flag_field = builder_.CreateStructGEP(status_type, suspension_status_, 0);
            auto *suspended = builder_.CreateLoad(Type::getInt1Ty(context_), flag_field);
            auto *unwind = BasicBlock::Create(context_, "effect.call.unwind", current_function_);
            auto *proceed = BasicBlock::Create(context_, "effect.call.proceed", current_function_);
            builder_.CreateCondBr(suspended, unwind, proceed);
            builder_.SetInsertPoint(unwind);
            propagate_suspension();
            builder_.SetInsertPoint(proceed);
        }
        if (abi.has_sret && sret_slot != nullptr) {
            result = builder_.CreateLoad(sret_storage_type(abi.result), sret_slot, "sret.value");
        } else if (!call->getType()->isVoidTy()) {
            result = abi.result.kind == ABIKind::Coerce
                ? abi_coerce(call, argument_type(instruction.type))
                : call;
        }
        if (result == nullptr)
            result = undef(argument_type(instruction.type));
        break;
    }
    case MirOpcode::HandleBegin:
        if (effect_context_slot_ != nullptr && effect_dispatch_context_type_ != nullptr) {
            const auto scope = instruction.handler_scope.value_or(instruction.id);
            auto *saved = saved_effect_contexts_.at(scope);
            builder_.CreateStore(
                builder_.CreateLoad(PointerType::getUnqual(context_), effect_context_slot_), saved);
            auto *context = active_effect_contexts_.at(scope);
            auto *old = builder_.CreateLoad(PointerType::getUnqual(context_), effect_context_slot_);
            auto *copy = BasicBlock::Create(context_, "effect.context.copy", current_function_);
            auto *clear = BasicBlock::Create(context_, "effect.context.clear", current_function_);
            auto *ready = BasicBlock::Create(context_, "effect.context.ready", current_function_);
            builder_.CreateCondBr(builder_.CreateICmpNE(old,
                                      ConstantPointerNull::get(PointerType::getUnqual(context_))),
                copy, clear);
            builder_.SetInsertPoint(copy);
            builder_.CreateMemCpy(context, Align(8), old, Align(8),
                module_.getDataLayout().getTypeAllocSize(effect_dispatch_context_type_));
            builder_.CreateBr(ready);
            builder_.SetInsertPoint(clear);
            builder_.CreateMemSet(context, builder_.getInt8(0),
                module_.getDataLayout().getTypeAllocSize(effect_dispatch_context_type_), Align(8));
            builder_.CreateBr(ready);
            builder_.SetInsertPoint(ready);
            auto *boundary_field
                = builder_.CreateStructGEP(effect_dispatch_context_type_, context, 0);
            auto *boundary = create_alloca(PointerType::getUnqual(context_), 8, "effect.boundary");
            builder_.CreateStore(
                builder_.CreateLoad(PointerType::getUnqual(context_), boundary_field), boundary);
            builder_.CreateStore(boundary, boundary_field);
            builder_.CreateStore(context, effect_context_slot_);
            if (const auto found = handle_context_slots_.find(scope);
                found != handle_context_slots_.end())
                builder_.CreateStore(boundary, found->second);
            auto *handle_result = handle_results_.at(scope);

            std::vector<Value *> providers;
            for (const auto value : instruction.operands) {
                const auto type = value_type_ids_.at(value);
                auto *storage = create_alloca(storage_type(type),
                    module_.getDataLayout().getABITypeAlign(storage_type(type)).value(),
                    "effect.handler.value");
                builder_.CreateStore(coerce(typed_value(value, type), storage_type(type)), storage);
                providers.push_back(storage);
            }
            for (const auto &binding : instruction.handler_bindings) {
                for (const auto &operation : binding.operations) {
                    const auto slot = dispatch_slot(
                        binding.effect_type, operation.name, operation.operation_arguments);
                    auto *wrapper = handler_wrapper(operation.function);
                    if (slot == std::numeric_limits<std::size_t>::max() || wrapper == nullptr)
                        continue;
                    auto *entry_pointer
                        = builder_.CreateInBoundsGEP(effect_dispatch_context_type_, context,
                            { builder_.getInt32(0), builder_.getInt32(1),
                                builder_.getInt32(static_cast<unsigned>(slot)) },
                            "effect.dispatch.entry");
                    auto *parent_entry = create_alloca(effect_dispatch_entry_type_,
                        module_.getDataLayout()
                            .getABITypeAlign(effect_dispatch_entry_type_)
                            .value(),
                        "effect.dispatch.parent");
                    builder_.CreateStore(
                        builder_.CreateLoad(effect_dispatch_entry_type_, entry_pointer),
                        parent_entry);
                    auto *receiver_field = builder_.CreateStructGEP(
                        effect_dispatch_entry_type_, entry_pointer, 0, "effect.dispatch.receiver");
                    auto *operation_field = builder_.CreateStructGEP(
                        effect_dispatch_entry_type_, entry_pointer, 1, "effect.dispatch.operation");
                    auto *parent_field = builder_.CreateStructGEP(
                        effect_dispatch_entry_type_, entry_pointer, 2, "effect.dispatch.parent");
                    auto *scope_field = builder_.CreateStructGEP(
                        effect_dispatch_entry_type_, entry_pointer, 3, "effect.dispatch.scope");
                    auto *result_field = builder_.CreateStructGEP(
                        effect_dispatch_entry_type_, entry_pointer, 4, "effect.dispatch.result");
                    auto *result_size_field = builder_.CreateStructGEP(effect_dispatch_entry_type_,
                        entry_pointer, 5, "effect.dispatch.result.size");
                    const MirContinuationPoint *completion = nullptr;
                    for (const auto &block : current_mir_->blocks)
                        for (const auto &end : block.instructions)
                            if (end.opcode == MirOpcode::HandleEnd
                                && end.handler_scope == instruction.handler_scope)
                                if (const auto point = current_points_.find(end.id);
                                    point != current_points_.end())
                                    completion = point->second;
                    auto *completion_function
                        = builder_.CreateStructGEP(effect_dispatch_entry_type_, entry_pointer, 6);
                    auto *completion_site
                        = builder_.CreateStructGEP(effect_dispatch_entry_type_, entry_pointer, 7);
                    builder_.CreateStore(
                        continuation_functions_.at(current_mir_->id), completion_function);
                    assert(completion != nullptr);
                    builder_.CreateStore(continuation_site(*completion), completion_site);
                    builder_.CreateStore(providers[operation.entry], receiver_field);
                    builder_.CreateStore(wrapper, operation_field);
                    builder_.CreateStore(parent_entry, parent_field);
                    builder_.CreateStore(boundary, scope_field);
                    builder_.CreateStore(handle_result, result_field);
                    builder_.CreateStore(builder_.getInt64(module_.getDataLayout()
                                                 .getTypeAllocSize(argument_type(instruction.type))
                                                 .getFixedValue()),
                        result_size_field);
                }
            }
        }
        break;
    case MirOpcode::HandleEnd:
        if (lowering_continuation_) {
            const auto scope = instruction.handler_scope.value_or(instruction.id);
            auto *context = builder_.CreateLoad(
                PointerType::getUnqual(context_), handle_context_slots_.at(scope));
            auto *matches = builder_.CreateAnd(builder_.CreateNot(continuation_initial_),
                builder_.CreateICmpEQ(context, current_function_->getArg(3)));
            auto *complete
                = BasicBlock::Create(context_, "continuation.handle.complete", current_function_);
            auto *proceed
                = BasicBlock::Create(context_, "continuation.handle.proceed", current_function_);
            builder_.CreateCondBr(matches, complete, proceed);
            builder_.SetInsertPoint(complete);
            auto *body_type = argument_type(instruction.type);
            auto *body_value = instruction.operands.empty()
                ? undef(body_type)
                : typed_value(instruction.operands.front(), instruction.type);
            auto *status_type
                = StructType::get(Type::getInt1Ty(context_), PointerType::getUnqual(context_));
            auto *flag_field = builder_.CreateStructGEP(status_type, suspension_status_, 0);
            auto *suspended = builder_.CreateLoad(Type::getInt1Ty(context_), flag_field);
            auto *use_handler
                = BasicBlock::Create(context_, "continuation.handle.handler", current_function_);
            auto *use_body
                = BasicBlock::Create(context_, "continuation.handle.body", current_function_);
            if (instruction.operands.empty()) {
                auto *impossible = BasicBlock::Create(
                    context_, "continuation.handle.impossible", current_function_);
                builder_.CreateCondBr(suspended, use_handler, impossible);
                builder_.SetInsertPoint(impossible);
                builder_.CreateUnreachable();
            } else {
                builder_.CreateCondBr(suspended, use_handler, use_body);
            }
            builder_.SetInsertPoint(use_handler);
            builder_.CreateStore(builder_.CreateLoad(body_type, handle_results_.at(scope)),
                current_function_->getArg(2));
            builder_.CreateStore(builder_.getFalse(), flag_field);
            leave_continuation_owner(false, true);
            builder_.CreateRetVoid();
            builder_.SetInsertPoint(use_body);
            builder_.CreateStore(coerce(body_value, body_type), current_function_->getArg(2));
            leave_continuation_owner(false, true);
            builder_.CreateRetVoid();
            builder_.SetInsertPoint(proceed);
        }
        if (effect_context_slot_ != nullptr) {
            const auto scope = instruction.handler_scope.value_or(instruction.id);
            if (const auto found = saved_effect_contexts_.find(scope);
                found != saved_effect_contexts_.end()) {
                builder_.CreateStore(
                    builder_.CreateLoad(PointerType::getUnqual(context_), found->second),
                    effect_context_slot_);
            }
        }
        {
            // Nested boundaries also consume their suspension inside an outer continuation.
            if (suspension_status_ != nullptr
                && handle_results_.contains(instruction.handler_scope.value_or(instruction.id))
                && handle_context_slots_.contains(
                    instruction.handler_scope.value_or(instruction.id))) {
                const auto scope = instruction.handler_scope.value_or(instruction.id);
                auto *status_type
                    = StructType::get(Type::getInt1Ty(context_), PointerType::getUnqual(context_));
                auto *flag_field = builder_.CreateStructGEP(status_type, suspension_status_, 0);
                auto *scope_field = builder_.CreateStructGEP(status_type, suspension_status_, 1);
                auto *suspended = builder_.CreateLoad(Type::getInt1Ty(context_), flag_field);
                auto *target = builder_.CreateLoad(PointerType::getUnqual(context_), scope_field);
                auto *matching = builder_.CreateAnd(suspended,
                    builder_.CreateICmpEQ(target,
                        builder_.CreateLoad(
                            PointerType::getUnqual(context_), handle_context_slots_.at(scope))));
                auto *use_handler
                    = BasicBlock::Create(context_, "effect.handle.return", current_function_);
                auto *use_body
                    = BasicBlock::Create(context_, "effect.handle.body", current_function_);
                auto *join = BasicBlock::Create(context_, "effect.handle.join", current_function_);
                if (instruction.operands.empty()) {
                    builder_.CreateCondBr(matching, use_handler, use_body);
                    builder_.SetInsertPoint(use_body);
                    builder_.CreateUnreachable();
                } else {
                    builder_.CreateCondBr(matching, use_handler, use_body);
                }
                builder_.SetInsertPoint(use_handler);
                auto *handler_value = builder_.CreateLoad(
                    argument_type(instruction.type), handle_results_.at(scope));
                builder_.CreateStore(builder_.getFalse(), flag_field);
                builder_.CreateBr(join);
                if (!instruction.operands.empty()) {
                    builder_.SetInsertPoint(use_body);
                    auto *body_value = typed_value(instruction.operands.front(), instruction.type);
                    builder_.CreateBr(join);
                    builder_.SetInsertPoint(join);
                    auto *merged = builder_.CreatePHI(argument_type(instruction.type), 2);
                    merged->addIncoming(handler_value, use_handler);
                    merged->addIncoming(body_value, use_body);
                    result = merged;
                } else {
                    builder_.SetInsertPoint(join);
                    auto *merged = builder_.CreatePHI(argument_type(instruction.type), 1);
                    merged->addIncoming(handler_value, use_handler);
                    result = merged;
                }
            } else {
                if (!instruction.operands.empty())
                    result = typed_value(instruction.operands.front(), instruction.type);
                else
                    result = undef(argument_type(instruction.type));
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
            const auto slot = dispatch_slot(*instruction.effect_type, *instruction.effect_operation,
                instruction.generic_arguments);
            if (slot == std::numeric_limits<std::size_t>::max()) {
                result = undef(argument_type(instruction.type));
                break;
            }
            auto *context
                = builder_.CreateLoad(PointerType::getUnqual(context_), effect_context_slot_);
            auto *missing = BasicBlock::Create(context_, "effect.missing", current_function_);
            auto *invoke = BasicBlock::Create(context_, "effect.invoke", current_function_);
            auto *resume = BasicBlock::Create(context_, "effect.resume", current_function_);
            builder_.CreateCondBr(builder_.CreateICmpEQ(context,
                                      ConstantPointerNull::get(PointerType::getUnqual(context_))),
                missing, invoke);
            builder_.SetInsertPoint(missing);
            emit_panic();
            builder_.CreateUnreachable();
            builder_.SetInsertPoint(invoke);
            auto *entry_pointer = builder_.CreateInBoundsGEP(effect_dispatch_context_type_, context,
                { builder_.getInt32(0), builder_.getInt32(1),
                    builder_.getInt32(static_cast<unsigned>(slot)) },
                "effect.dispatch.entry");
            auto *receiver_field = builder_.CreateStructGEP(
                effect_dispatch_entry_type_, entry_pointer, 0, "effect.dispatch.receiver");
            auto *scope_field = builder_.CreateStructGEP(
                effect_dispatch_entry_type_, entry_pointer, 3, "effect.dispatch.scope");
            auto *handler_result_field = builder_.CreateStructGEP(
                effect_dispatch_entry_type_, entry_pointer, 4, "effect.dispatch.result");
            auto *result_size_field = builder_.CreateStructGEP(
                effect_dispatch_entry_type_, entry_pointer, 5, "effect.dispatch.result.size");
            auto *receiver = builder_.CreateLoad(PointerType::getUnqual(context_), receiver_field);
            auto *scope = builder_.CreateLoad(PointerType::getUnqual(context_), scope_field);
            auto *handler_result
                = builder_.CreateLoad(PointerType::getUnqual(context_), handler_result_field);
            auto *handler_result_size
                = builder_.CreateLoad(Type::getInt64Ty(context_), result_size_field);
            auto *available = BasicBlock::Create(context_, "effect.available", current_function_);
            Function *static_wrapper = nullptr;
            if (instruction.static_handler.has_value())
                static_wrapper = handler_wrapper(*instruction.static_handler);
            Value *operation = nullptr;
            if (static_wrapper == nullptr) {
                auto *operation_field = builder_.CreateStructGEP(
                    effect_dispatch_entry_type_, entry_pointer, 1, "effect.dispatch.operation");
                operation = builder_.CreateLoad(PointerType::getUnqual(context_), operation_field);
                builder_.CreateCondBr(
                    builder_.CreateICmpEQ(
                        operation, ConstantPointerNull::get(PointerType::getUnqual(context_))),
                    missing, available);
            } else {
                builder_.CreateBr(available);
            }
            builder_.SetInsertPoint(available);
            auto *operation_result_type = argument_type(instruction.type);
            auto *result_storage = create_alloca(operation_result_type,
                module_.getDataLayout().getABITypeAlign(operation_result_type).value(),
                "effect.result");
            auto *masked_context
                = create_alloca(effect_dispatch_context_type_, 8, "effect.context.masked");
            builder_.CreateMemCpy(masked_context, Align(8), context, Align(8),
                module_.getDataLayout().getTypeAllocSize(effect_dispatch_context_type_));
            for (const auto operation_slot : effect_dispatch_groups_.at(*instruction.effect_type)) {
                auto *masked_entry
                    = builder_.CreateInBoundsGEP(effect_dispatch_context_type_, masked_context,
                        { builder_.getInt32(0), builder_.getInt32(1),
                            builder_.getInt32(static_cast<unsigned>(operation_slot)) });
                auto *parent_field
                    = builder_.CreateStructGEP(effect_dispatch_entry_type_, masked_entry, 2);
                auto *parent_entry
                    = builder_.CreateLoad(PointerType::getUnqual(context_), parent_field);
                // Unused variadic arities have no binding or parent in this context.
                auto *source = builder_.CreateSelect(
                    builder_.CreateIsNotNull(parent_entry), parent_entry, masked_entry);
                builder_.CreateStore(
                    builder_.CreateLoad(effect_dispatch_entry_type_, source), masked_entry);
            }
            const auto argument_count = instruction.operands.size();
            auto *argv_type = ArrayType::get(PointerType::getUnqual(context_),
                static_cast<unsigned>(std::max<std::size_t>(1, argument_count)));
            auto *argv = create_alloca(argv_type, 8, "effect.arguments");
            for (std::size_t index = 0; index < argument_count; ++index) {
                const auto value_id = instruction.operands[index];
                const auto type_id = value_type_ids_.contains(value_id)
                    ? value_type_ids_.at(value_id)
                    : instruction.type;
                auto *argument_storage = create_alloca(storage_type(type_id),
                    module_.getDataLayout().getABITypeAlign(storage_type(type_id)).value(),
                    "effect.argument");
                builder_.CreateStore(coerce(typed_value(value_id, type_id), storage_type(type_id)),
                    argument_storage);
                auto *argument_pointer = builder_.CreateInBoundsGEP(argv_type, argv,
                    { builder_.getInt32(0), builder_.getInt32(static_cast<unsigned>(index)) });
                builder_.CreateStore(argument_storage, argument_pointer);
            }
            auto *invocation_type = task_invocation_type(context_);
            auto *invocation = create_alloca(invocation_type, 8, "effect.invocation");
            const auto store_invocation = [&](unsigned index, Value *item) {
                auto *field = builder_.CreateStructGEP(invocation_type, invocation, index);
                builder_.CreateStore(item, field);
            };
            const auto point = current_points_.find(instruction.id);
            if (point == current_points_.end()) {
                emit_panic();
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
            if (program_.test_mode)
                store_invocation(8, diagnostic_metadata(instruction));
            store_invocation(6,
                builder_.CreateLoad(PointerType::getUnqual(context_),
                    builder_.CreateStructGEP(effect_dispatch_entry_type_, entry_pointer, 6)));
            store_invocation(7,
                builder_.CreateLoad(PointerType::getUnqual(context_),
                    builder_.CreateStructGEP(effect_dispatch_entry_type_, entry_pointer, 7)));
            auto *continuation_result = create_alloca(argument_type(current_mir_->return_type),
                module_.getDataLayout()
                    .getABITypeAlign(argument_type(current_mir_->return_type))
                    .value(),
                "effect.continuation.result");
            store_invocation(9, continuation_result);
            const auto result_size
                = module_.getDataLayout().getTypeAllocSize(operation_result_type).getFixedValue();
            store_invocation(10, builder_.getInt64(result_size));
            store_invocation(11,
                builder_.getInt64(
                    module_.getDataLayout().getABITypeAlign(operation_result_type).value()));
            // TypeId is a module-local signature token generated from the
            // statically checked operation result type.
            store_invocation(12, builder_.getInt64(static_cast<std::uint64_t>(instruction.type)));
            auto *wrapper_type = FunctionType::get(Type::getVoidTy(context_),
                { PointerType::getUnqual(context_), PointerType::getUnqual(context_),
                    PointerType::getUnqual(context_), PointerType::getUnqual(context_) },
                false);
            if (static_wrapper != nullptr)
                builder_.CreateCall(static_wrapper, { receiver, argv, invocation, masked_context });
            else
                builder_.CreateCall(
                    wrapper_type, operation, { receiver, argv, invocation, masked_context });
            auto *status_type
                = StructType::get(Type::getInt1Ty(context_), PointerType::getUnqual(context_));
            auto *forwarded = builder_.CreateLoad(
                builder_.getInt1Ty(), builder_.CreateStructGEP(status_type, suspension_status_, 0));
            auto *forwarded_block
                = BasicBlock::Create(context_, "effect.forwarded", current_function_);
            auto *completed_block
                = BasicBlock::Create(context_, "effect.completed", current_function_);
            builder_.CreateCondBr(forwarded, forwarded_block, completed_block);
            builder_.SetInsertPoint(forwarded_block);
            propagate_suspension();
            builder_.SetInsertPoint(completed_block);
            auto *suspend = BasicBlock::Create(context_, "effect.suspend", current_function_);
            builder_.CreateBr(suspend);
            builder_.SetInsertPoint(suspend);
            if (lowering_continuation_) {
                auto *same_scope = builder_.CreateAnd(builder_.CreateNot(continuation_initial_),
                    builder_.CreateICmpEQ(scope, current_function_->getArg(3)));
                auto *replace = BasicBlock::Create(
                    context_, "effect.replace.continuation", current_function_);
                auto *forward
                    = BasicBlock::Create(context_, "effect.forward.suspension", current_function_);
                builder_.CreateCondBr(same_scope, replace, forward);
                builder_.SetInsertPoint(replace);
                if (current_mir_->unwind_entry) {
                    builder_.CreateStore(scope, slots_.at(*current_mir_->unwind_target));
                    builder_.CreateStore(handler_result, slots_.at(*current_mir_->unwind_result));
                    builder_.CreateStore(
                        handler_result_size, slots_.at(*current_mir_->unwind_result_size));
                    builder_.CreateBr(blocks_.at(*current_mir_->unwind_entry));
                } else {
                    builder_.CreateMemCpy(current_function_->getArg(2), Align(1), handler_result,
                        Align(1), handler_result_size);
                    leave_continuation_owner(false, true);
                    builder_.CreateRetVoid();
                }
                builder_.SetInsertPoint(forward);
            }
            builder_.CreateStore(
                builder_.getTrue(), builder_.CreateStructGEP(status_type, suspension_status_, 0));
            builder_.CreateStore(
                scope, builder_.CreateStructGEP(status_type, suspension_status_, 1));
            propagate_suspension();
            builder_.SetInsertPoint(resume);
            if (!value_type(instruction.type)->isVoidTy())
                result = builder_.CreateLoad(
                    argument_type(instruction.type), result_storage, "effect.result.value");
            else
                result = nullptr;
        }
        break;
    case MirOpcode::Resume:
        if (current_mir_ == nullptr || current_mir_->role != FunctionRole::Handler) {
            result = undef(argument_type(instruction.type));
            break;
        }
        {
            auto *pointer = PointerType::getUnqual(context_);
            auto *invocation_type = task_invocation_type(context_);
            Value *invocation
                = current_function_->getArg(function_abis_.at(current_mir_->id).has_sret ? 2 : 1);
            if (lowering_continuation_) {
                auto *frame_type = continuation_frame_types_.at(current_mir_->id);
                auto *field = builder_.CreateInBoundsGEP(frame_type, continuation_frame_,
                    { builder_.getInt32(0), builder_.getInt32(4) });
                invocation = builder_.CreateLoad(pointer, field);
            }
            const auto load_invocation = [&](unsigned index) -> Value * {
                auto *field = builder_.CreateStructGEP(invocation_type, invocation, index);
                return builder_.CreateLoad(pointer, field);
            };
            auto *operation_result = load_invocation(3);
            if (!instruction.operands.empty()) {
                const auto operand_id = instruction.operands.front();
                const auto operand_type = value_type_ids_.contains(operand_id)
                    ? value_type_ids_.at(operand_id)
                    : instruction.type;
                builder_.CreateStore(
                    coerce(typed_value(operand_id, operand_type), argument_type(operand_type)),
                    operation_result);
            }
            auto *resume_type = argument_type(instruction.type);
            auto *resume_result = create_alloca(resume_type,
                module_.getDataLayout().getABITypeAlign(resume_type).value(),
                "effect.resume.result");
            auto *callback_type = FunctionType::get(Type::getVoidTy(context_),
                { pointer, pointer, pointer, pointer, Type::getInt8Ty(context_) }, false);
            builder_.CreateCall(callback_type, load_invocation(0),
                { load_invocation(1), operation_result, resume_result, load_invocation(2),
                    builder_.getInt8(0) });
            auto *status_type
                = StructType::get(Type::getInt1Ty(context_), pointer, Type::getInt1Ty(context_));
            auto *suspended = builder_.CreateLoad(
                builder_.getInt1Ty(), builder_.CreateStructGEP(status_type, suspension_status_, 0));
            auto *unwind = BasicBlock::Create(context_, "effect.resume.unwind", current_function_);
            auto *proceed
                = BasicBlock::Create(context_, "effect.resume.proceed", current_function_);
            builder_.CreateCondBr(suspended, unwind, proceed);
            builder_.SetInsertPoint(unwind);
            propagate_suspension();
            builder_.SetInsertPoint(proceed);
            result = builder_.CreateLoad(resume_type, resume_result);
        }
        break;
    case MirOpcode::DiagnosticFormat:
        if (instruction.diagnostic_type.has_value()) {
            const auto source_type = *instruction.diagnostic_type;
            Value *source = nullptr;
            if (!instruction.slots.empty())
                source = slot_value(instruction.slots.front(), source_type);
            else if (!instruction.operands.empty())
                source = typed_value(instruction.operands.front(), source_type);
            if (source != nullptr) {
                auto *saved_stack = builder_.CreateStackSave();
                auto *buffer = builder_.CreateAlloca(
                    ArrayType::get(builder_.getInt8Ty(), diagnostic_buffer_capacity), nullptr,
                    "diagnostic.buffer");
                auto *position
                    = builder_.CreateAlloca(builder_.getInt64Ty(), nullptr, "diagnostic.position");
                auto *failed
                    = builder_.CreateAlloca(builder_.getInt1Ty(), nullptr, "diagnostic.failed");
                builder_.CreateStore(builder_.getInt64(0), position);
                builder_.CreateStore(builder_.getFalse(), failed);
                auto *formatter = diagnostic_function(source_type, false);
                builder_.CreateCall(formatter, { source, buffer, position, failed });
                auto *remaining = builder_.CreateLoad(builder_.getInt64Ty(), position);
                auto *flush
                    = BasicBlock::Create(context_, "diagnostic.final.flush", current_function_);
                auto *done
                    = BasicBlock::Create(context_, "diagnostic.final.done", current_function_);
                builder_.CreateCondBr(
                    builder_.CreateAnd(builder_.CreateICmpNE(remaining, builder_.getInt64(0)),
                        builder_.CreateNot(builder_.CreateLoad(builder_.getInt1Ty(), failed))),
                    flush, done);
                builder_.SetInsertPoint(flush);
                if (instruction.diagnostic_stderr) {
                    auto *handle_type = IntegerType::get(
                        context_, module_.getDataLayout().getPointerSizeInBits());
                    builder_.CreateCall(module_.getFunction("ryo_rt_write"),
                        { ConstantInt::get(handle_type, 2), buffer, remaining,
                            ConstantPointerNull::get(PointerType::get(context_, 0)) });
                } else {
                    builder_.CreateCall(module_.getFunction("ryo_rt_write"),
                        { builder_.getInt64(1), buffer, remaining,
                            ConstantPointerNull::get(PointerType::get(context_, 0)) });
                }
                builder_.CreateBr(done);
                builder_.SetInsertPoint(done);
                builder_.CreateStackRestore(saved_stack);
            }
        }
        result = undef(argument_type(instruction.type));
        break;
    case MirOpcode::ConstructTuple: {
        auto *tuple = cast<StructType>(storage_type(instruction.type));
        Value *value = UndefValue::get(tuple);
        const auto id = semantic_type(instruction.type)->id;
        for (std::size_t i = 0; i < instruction.operands.size(); ++i) {
            const auto index = physical_index(id, i);
            value = builder_.CreateInsertValue(
                value, coerce(operand(i), tuple->getElementType(index)), { index });
        }
        result = value;
        break;
    }
    case MirOpcode::ConstructStruct: {
        auto *structure = cast<StructType>(storage_type(instruction.type));
        Value *copy = UndefValue::get(structure);
        for (std::size_t index = 0; index < instruction.operands.size(); ++index) {
            const auto destination
                = field_index(instruction.type, instruction.members[index]).value();
            copy = builder_.CreateInsertValue(copy,
                coerce(operand(index), structure->getElementType(destination)), { destination });
        }
        result = copy;
        break;
    }
    case MirOpcode::ConstructArray: {
        auto *array = cast<ArrayType>(storage_type(instruction.type));
        Value *result_value = UndefValue::get(array);
        for (std::size_t index = 0; index < instruction.operands.size(); ++index)
            result_value = builder_.CreateInsertValue(result_value,
                coerce(operand(index), array->getElementType()), { static_cast<unsigned>(index) });
        result = result_value;
        break;
    }
    case MirOpcode::ConstructEnum: {
        auto *object = create_alloca(storage_type(instruction.type), 0, "object");
        const auto tag = variant_index(instruction.type, *instruction.variant).value();
        const auto value = enum_variant_value(instruction.type, *instruction.variant)
                               .value_or(BigInt(static_cast<std::int64_t>(tag)));
        const auto *layout = enum_layout(instruction.type);
        const auto bits = layout->tag_type->getIntegerBitWidth();
        builder_.CreateStore(
            ConstantInt::get(context_, APInt(bits, ArrayRef<std::uint64_t>(value.words(bits)))),
            enum_tag_address(instruction.type, object));
        if (!instruction.operands.empty()) {
            const auto &variant = *variant_record(instruction.type, *instruction.variant);
            if (!is_zero_sized(*variant.payload)) {
                auto *stored = coerce(operand(0), storage_type(*variant.payload));
                builder_.CreateStore(
                    stored, enum_payload_address(instruction.type, object, *instruction.variant));
            }
        }
        result = builder_.CreateLoad(storage_type(instruction.type), object, "enum.value");
        break;
    }
    case MirOpcode::Initialize:
    case MirOpcode::Assign:
        if (instruction.destination.has_value() && !instruction.operands.empty()) {
            const auto &destination_slot = current_mir_->slots[instruction.destination.value()];
            if (is_zero_sized(destination_slot.type))
                break;
            auto *pointer = slot_address(*instruction.destination);
            if (pointer != nullptr) {
                auto *stored = typed_value(instruction.operands.back(), destination_slot.type);
                stored = coerce(stored, slot_value_type(destination_slot));
                auto *store = builder_.CreateStore(stored, pointer);
                const auto alignment = location_alignment(destination_slot);
                const auto natural_alignment
                    = module_.getDataLayout()
                          .getABITypeAlign(store->getValueOperand()->getType())
                          .value();
                if (alignment != natural_alignment)
                    store->setAlignment(Align(std::max<std::uint64_t>(1, alignment)));
            } else {
                result_.diagnostics.emplace_back(
                    DiagnosticPhase::Backend, "MIR write address could not be lowered");
            }
        }
        break;
    }
    save_result(instruction, result);
}

void LlvmBackend::add_phi_incoming(
    const MirFunction &function, const std::unordered_map<BlockId, BasicBlock *> &predecessors)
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
            auto *predecessor = predecessors.at(block.id);
            auto saved = builder_.saveIP();
            builder_.SetInsertPoint(predecessor->getTerminator());
            std::size_t index = 0;
            for (auto &instruction : *target->second) {
                auto *phi = dyn_cast<PHINode>(&instruction);
                if (phi == nullptr)
                    break;
                if (index < edge.arguments.size() && index < target_mir->parameters.size()) {
                    phi->addIncoming(
                        value(edge.arguments[index], target_mir->parameters[index].type),
                        predecessor);
                }
                ++index;
            }
            builder_.restoreIP(saved);
        }
    }
}

BasicBlock *LlvmBackend::continuation_edge(const MirEdge &edge)
{
    auto *target = blocks_.at(edge.target);
    if (!lowering_continuation_ || edge.arguments.empty())
        return target;
    auto *transfer = BasicBlock::Create(context_, "continuation.edge", current_function_);
    auto saved = builder_.saveIP();
    builder_.SetInsertPoint(transfer);
    const auto block = std::find_if(current_mir_->blocks.begin(), current_mir_->blocks.end(),
        [&](const MirBlock &candidate) { return candidate.id == edge.target; });
    if (block != current_mir_->blocks.end()) {
        for (std::size_t i = 0; i < edge.arguments.size() && i < block->parameters.size(); ++i) {
            const auto &parameter = block->parameters[i];
            auto *incoming = value(edge.arguments[i], parameter.type);
            builder_.CreateStore(incoming, value_slots_.at(parameter.value));
        }
    }
    builder_.CreateBr(target);
    builder_.restoreIP(saved);
    return transfer;
}

void LlvmBackend::lower_terminator(const MirTerminator &terminator)
{
    current_source_span_ = terminator.span;
    trace_source_location(terminator.span);
    switch (terminator.kind) {
    case MirTerminatorKind::Unwind: {
        auto *pointer = PointerType::getUnqual(context_);
        auto *status_type = StructType::get(builder_.getInt1Ty(), pointer, builder_.getInt1Ty());
        auto *target = builder_.CreateLoad(pointer, slots_.at(*current_mir_->unwind_target));
        if (lowering_continuation_) {
            auto *cancelled = builder_.CreateLoad(
                builder_.getInt1Ty(), builder_.CreateStructGEP(status_type, suspension_status_, 2));
            auto *cancelled_done
                = BasicBlock::Create(context_, "cleanup.cancelled", current_function_);
            auto *cleanup_result
                = BasicBlock::Create(context_, "cleanup.result", current_function_);
            builder_.CreateCondBr(cancelled, cancelled_done, cleanup_result);
            builder_.SetInsertPoint(cancelled_done);
            leave_continuation_owner(false, false);
            builder_.CreateRetVoid();
            builder_.SetInsertPoint(cleanup_result);
        }
        builder_.CreateStore(
            builder_.getTrue(), builder_.CreateStructGEP(status_type, suspension_status_, 0));
        builder_.CreateStore(target, builder_.CreateStructGEP(status_type, suspension_status_, 1));
        if (lowering_continuation_) {
            auto *result = builder_.CreateLoad(pointer, slots_.at(*current_mir_->unwind_result));
            auto *matches = builder_.CreateAnd(builder_.CreateNot(continuation_initial_),
                builder_.CreateAnd(builder_.CreateICmpEQ(target, current_function_->getArg(3)),
                    builder_.CreateICmpNE(result, ConstantPointerNull::get(pointer))));
            auto *complete = BasicBlock::Create(context_, "cleanup.complete", current_function_);
            auto *forward = BasicBlock::Create(context_, "cleanup.forward", current_function_);
            builder_.CreateCondBr(matches, complete, forward);
            builder_.SetInsertPoint(complete);
            builder_.CreateMemCpy(current_function_->getArg(2), Align(1), result, Align(1),
                builder_.CreateLoad(
                    builder_.getInt64Ty(), slots_.at(*current_mir_->unwind_result_size)));
            builder_.CreateStore(
                builder_.getFalse(), builder_.CreateStructGEP(status_type, suspension_status_, 0));
            leave_continuation_owner(false, true);
            builder_.CreateRetVoid();
            builder_.SetInsertPoint(forward);
        }
        route_suspension();
        break;
    }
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
                builder_.CreateStore(
                    coerce(value(terminator.operands.front(), current_mir_->return_type),
                        returned_type),
                    returned);
            else
                builder_.CreateStore(undef(returned_type), returned);
            auto *initial_return
                = BasicBlock::Create(context_, "initial.return", current_function_);
            auto *resumed_return
                = BasicBlock::Create(context_, "resumed.return", current_function_);
            builder_.CreateCondBr(continuation_initial_, initial_return, resumed_return);
            builder_.SetInsertPoint(initial_return);
            builder_.CreateStore(
                builder_.CreateLoad(returned_type, returned), current_function_->getArg(2));
            leave_continuation_owner(false, false);
            builder_.CreateRetVoid();
            builder_.SetInsertPoint(resumed_return);
            auto *parent = load_parent(1);
            auto *has_parent = builder_.CreateICmpNE(parent, ConstantPointerNull::get(pointer));
            auto *forward = BasicBlock::Create(context_, "continuation.forward", current_function_);
            auto *finish = BasicBlock::Create(context_, "continuation.finish", current_function_);
            builder_.CreateCondBr(has_parent, forward, finish);
            builder_.SetInsertPoint(forward);
            auto *callback_type = FunctionType::get(Type::getVoidTy(context_),
                { pointer, pointer, pointer, pointer, Type::getInt8Ty(context_) }, false);
            builder_.CreateCall(callback_type, parent,
                { load_parent(2), returned, current_function_->getArg(2),
                    current_function_->getArg(3), current_function_->getArg(4) });
            leave_continuation_owner(true, false);
            builder_.CreateRetVoid();
            builder_.SetInsertPoint(finish);
            if (current_mir_->role == FunctionRole::Handler) {
                auto *invocation = load_parent(4);
                auto *invocation_type = task_invocation_type(context_);
                auto *handler_result_field
                    = builder_.CreateStructGEP(invocation_type, invocation, 4);
                auto *handler_result = builder_.CreateLoad(pointer, handler_result_field);
                builder_.CreateMemCpy(handler_result,
                    module_.getDataLayout().getABITypeAlign(returned_type), returned,
                    module_.getDataLayout().getABITypeAlign(returned_type),
                    module_.getDataLayout().getTypeAllocSize(returned_type));
                const auto invocation_field = [&](unsigned index) {
                    return builder_.CreateLoad(
                        pointer, builder_.CreateStructGEP(invocation_type, invocation, index));
                };
                auto *complete = BasicBlock::Create(
                    context_, "handler.continuation.complete", current_function_);
                auto *outward = BasicBlock::Create(
                    context_, "handler.continuation.outward", current_function_);
                builder_.CreateCondBr(
                    builder_.CreateICmpEQ(invocation_field(2), current_function_->getArg(3)),
                    complete, outward);
                builder_.SetInsertPoint(outward);
                // A completion outside the waiting continuation's delimiter abandons
                // that continuation; only inward completion follows boundary callbacks.
                auto *selected_boundary = invocation_field(2);
                auto *search
                    = BasicBlock::Create(context_, "handler.boundary.search", current_function_);
                auto *inspect
                    = BasicBlock::Create(context_, "handler.boundary.inspect", current_function_);
                auto *parent
                    = BasicBlock::Create(context_, "handler.boundary.parent", current_function_);
                auto *abandon
                    = BasicBlock::Create(context_, "handler.boundary.abandon", current_function_);
                auto *forward_boundary
                    = BasicBlock::Create(context_, "handler.boundary.forward", current_function_);
                builder_.CreateBr(search);
                builder_.SetInsertPoint(search);
                auto *boundary = builder_.CreatePHI(pointer, 2);
                boundary->addIncoming(current_function_->getArg(3), outward);
                builder_.CreateCondBr(
                    builder_.CreateICmpEQ(boundary, ConstantPointerNull::get(pointer)),
                    forward_boundary, inspect);
                builder_.SetInsertPoint(inspect);
                builder_.CreateCondBr(
                    builder_.CreateICmpEQ(boundary, selected_boundary), abandon, parent);
                builder_.SetInsertPoint(parent);
                boundary->addIncoming(builder_.CreateLoad(pointer, boundary), parent);
                builder_.CreateBr(search);
                builder_.SetInsertPoint(abandon);
                auto *status_type = StructType::get(
                    Type::getInt1Ty(context_), pointer, Type::getInt1Ty(context_));
                builder_.CreateStore(builder_.getTrue(),
                    builder_.CreateStructGEP(status_type, suspension_status_, 0));
                builder_.CreateStore(selected_boundary,
                    builder_.CreateStructGEP(status_type, suspension_status_, 1));
                leave_continuation_owner(true, false);
                builder_.CreateRetVoid();
                builder_.SetInsertPoint(forward_boundary);
                builder_.CreateCall(callback_type, invocation_field(6),
                    { invocation_field(7), returned, current_function_->getArg(2),
                        current_function_->getArg(3), current_function_->getArg(4) });
                leave_continuation_owner(true, false);
                builder_.CreateRetVoid();
                builder_.SetInsertPoint(complete);
            }
            builder_.CreateMemCpy(current_function_->getArg(2),
                module_.getDataLayout().getABITypeAlign(returned_type), returned,
                module_.getDataLayout().getABITypeAlign(returned_type),
                module_.getDataLayout().getTypeAllocSize(returned_type));
            leave_continuation_owner(true, false);
            builder_.CreateRetVoid();
            break;
        }
        if (current_sret_ != nullptr) {
            if (!terminator.operands.empty()) {
                auto *returned = value(terminator.operands.front(), current_mir_->return_type);
                builder_.CreateStore(
                    coerce(returned, sret_storage_type(function_abis_.at(current_mir_->id).result)),
                    current_sret_);
            }
            builder_.CreateRetVoid();
        } else if (current_function_->getReturnType()->isVoidTy() || terminator.operands.empty()) {
            builder_.CreateRetVoid();
        } else {
            auto *returned = value(terminator.operands.front(), current_mir_->return_type);
            builder_.CreateRet(coerce(returned, current_function_->getReturnType()));
        }
        break;
    case MirTerminatorKind::ConditionalBranch:
        if (terminator.successors.size() == 2 && !terminator.operands.empty()) {
            auto *condition
                = coerce(typed_value(terminator.operands.front(), 0), Type::getInt1Ty(context_));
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
            const auto enum_type
                = type_found == value_type_ids_.end() ? TypeId { 0 } : type_found->second;
            auto *object = value(terminator.operands.front(), enum_type);
            auto *tag = enum_tag(enum_type, object);
            auto *switch_inst
                = builder_.CreateSwitch(tag, continuation_edge(terminator.successors.front()),
                    static_cast<unsigned>(terminator.successors.size()));
            for (const auto &edge : terminator.successors) {
                const auto index = variant_index(enum_type, *edge.variant).value();
                const auto value = enum_variant_value(enum_type, *edge.variant)
                                       .value_or(BigInt(static_cast<std::int64_t>(index)));
                auto *target = continuation_edge(edge);
                const auto *layout = enum_layout(enum_type);
                const auto bits = layout->tag_type->getIntegerBitWidth();
                switch_inst->addCase(ConstantInt::get(context_,
                                         APInt(bits, ArrayRef<std::uint64_t>(value.words(bits)))),
                    target);
            }
            if (std::ranges::any_of(terminator.successors, [](const auto &edge) {
                    return edge.likelihood != MirEdge::Likelihood::Unspecified;
                })) {
                SmallVector<uint32_t> weights { 1 };
                for (const auto &edge : terminator.successors)
                    weights.push_back(edge.likelihood == MirEdge::Likelihood::Likely ? 2000 : 1);
                switch_inst->setMetadata(
                    LLVMContext::MD_prof, MDBuilder(context_).createBranchWeights(weights));
            }
        }
        break;
    case MirTerminatorKind::Panic:
    case MirTerminatorKind::Abort:
        emit_panic();
        builder_.CreateUnreachable();
        break;
    case MirTerminatorKind::Unreachable:
        builder_.CreateUnreachable();
        break;
    }
}

void LlvmBackend::lower_function(const MirFunction &function)
{
    builder_.SetCurrentDebugLocation(DebugLoc());
    if (function.external_symbol.has_value())
        return;
    current_mir_ = &function;
    current_source_span_ = { };
    current_function_ = functions_.at(function.id);
    const auto &abi = function_abis_.at(function.id);
    const auto hidden_offset = abi.has_sret ? 1U : 0U;
    continuation_owner_ = nullptr;
    continuation_owner_anchor_ = nullptr;
    continuation_owner_function_ = nullptr;
    continuation_allocation_site_ = 0;
    suspension_status_
        = abi.effect_context ? current_function_->getArg(4 + hidden_offset) : nullptr;
    lowering_continuation_ = false;
    caller_metadata_ = abi.caller_metadata
        ? current_function_->getArg((abi.effect_context ? 5 : 0) + hidden_offset)
        : nullptr;
    current_sret_ = nullptr;
    values_.clear();
    value_slots_.clear();
    value_type_ids_.clear();
    known_lengths_.clear();
    slots_.clear();
    blocks_.clear();
    current_points_.clear();
    effect_context_slot_ = nullptr;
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
                handle_frame_indices_.emplace(
                    instruction.handler_scope.value_or(instruction.id), handle_index++);
            if (instruction.opcode == MirOpcode::HandleEnd)
                handle_end_blocks_.emplace(
                    instruction.handler_scope.value_or(instruction.id), block.id);
        }
    saved_effect_contexts_.clear();
    active_effect_contexts_.clear();
    if (function.has_continuation) {
        BasicBlock::Create(context_, "entry", current_function_);
        auto &entry = current_function_->getEntryBlock();
        if (function.requires_persistent_continuation) {
            builder_.SetInsertPoint(&entry, entry.begin());
            continuation_owner_ = builder_.CreateCall(
                module_.getFunction("ryo_rt_continuation_owner_create"), { }, "continuation.owner");
            continuation_owner_anchor_ = builder_.CreateCall(
                module_.getFunction("ryo_rt_continuation_owner_enter"), { continuation_owner_ });
            continuation_owner_function_ = current_function_;
        }
    } else {
        for (const auto &block : function.blocks)
            blocks_[block.id]
                = BasicBlock::Create(context_, "bb" + std::to_string(block.id), current_function_);
    }
    create_slots(function);
    builder_.SetInsertPoint(&current_function_->getEntryBlock());
    if (abi.effect_context)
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
    // Bind parameters and closure captures before publishing addresses in the
    // continuation frame. Captured roots may replace their local slot with an
    // environment field, and the frame must retain that final address.
    bind_parameters(function);
    if (function.has_continuation) {
        auto *pointer = PointerType::getUnqual(context_);
        auto *frame_type = continuation_frame_types_.at(function.id);
        continuation_frame_ = create_alloca(frame_type,
            module_.getDataLayout().getABITypeAlign(pointer).value(), "continuation.frame");
        const auto save_pointer = [&](std::size_t index, Value *pointer_value) {
            auto *field = builder_.CreateInBoundsGEP(frame_type, continuation_frame_,
                { builder_.getInt32(0), builder_.getInt32(static_cast<unsigned>(index)) });
            builder_.CreateStore(pointer_value, field);
        };
        if (program_.test_mode) {
            save_pointer(frame_type->getNumElements() - 1,
                caller_metadata_ ? caller_metadata_ : ConstantPointerNull::get(pointer));
        }
        save_pointer(0, effect_context_slot_);
        save_pointer(1, current_function_->getArg(2 + hidden_offset));
        save_pointer(2, current_function_->getArg(3 + hidden_offset));
        save_pointer(3, suspension_status_);
        save_pointer(4, current_function_->getArg(1 + hidden_offset));
        save_pointer(5,
            continuation_owner_ != nullptr
                ? continuation_owner_
                : static_cast<Value *>(ConstantPointerNull::get(pointer)));
        const auto &frame_slots = continuation_frame_slots_.at(function.id);
        for (std::size_t index = 0; index < frame_slots.size(); ++index) {
            const auto slot = frame_slots[index];
            save_pointer(6 + index,
                slots_.contains(slot) ? slots_.at(slot) : ConstantPointerNull::get(pointer));
        }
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
            const auto found = std::lower_bound(live_values.begin(), live_values.end(), id);
            if (found == live_values.end() || *found != id)
                continue;
            value_type_ids_.emplace(id, type);
            auto *value_type = argument_type(type);
            auto *slot = create_alloca(value_type,
                module_.getDataLayout().getABITypeAlign(value_type).value(),
                "continuation.value." + std::to_string(id));
            value_slots_.emplace(id, slot);
            save_pointer(
                6 + frame_slots.size() + static_cast<std::size_t>(found - live_values.begin()),
                slot);
        }
        const auto handle_base = 6 + frame_slots.size() + live_values.size();
        for (const auto &[scope, index] : handle_frame_indices_) {
            save_pointer(handle_base + 4 * index, active_effect_contexts_.at(scope));
            save_pointer(handle_base + 4 * index + 1, saved_effect_contexts_.at(scope));
            save_pointer(handle_base + 4 * index + 2, handle_results_.at(scope));
            save_pointer(handle_base + 4 * index + 3, handle_context_slots_.at(scope));
        }
        // Keep the frame and its captured storage alive in the ABI entry while
        // the shared body executes, including nested resumptions.
        auto *returned_type = argument_type(function.return_type);
        auto *returned = create_alloca(returned_type,
            module_.getDataLayout().getABITypeAlign(returned_type).value(), "initial.result");
        auto *site_type = ArrayType::get(pointer, 2);
        auto *site = create_alloca(
            site_type, module_.getDataLayout().getABITypeAlign(pointer).value(), "initial.site");
        builder_.CreateStore(continuation_frame_,
            builder_.CreateInBoundsGEP(
                site_type, site, { builder_.getInt32(0), builder_.getInt32(0) }));
        builder_.CreateStore(ConstantPointerNull::get(pointer),
            builder_.CreateInBoundsGEP(
                site_type, site, { builder_.getInt32(0), builder_.getInt32(1) }));
        builder_.CreateCall(continuation_functions_.at(function.id),
            { site, ConstantPointerNull::get(pointer), returned, ConstantPointerNull::get(pointer),
                builder_.getInt8(0) });
        auto *returned_value = builder_.CreateLoad(returned_type, returned);
        if (function.requires_persistent_continuation) {
            auto *release_owner
                = BasicBlock::Create(context_, "continuation.owner.release", current_function_);
            auto *keep_owner
                = BasicBlock::Create(context_, "continuation.owner.keep", current_function_);
            auto *finish_owner
                = BasicBlock::Create(context_, "continuation.owner.finish", current_function_);
            if (suspension_status_ != nullptr) {
                auto *status_type = StructType::get(
                    Type::getInt1Ty(context_), pointer, Type::getInt1Ty(context_));
                auto *suspended = builder_.CreateLoad(Type::getInt1Ty(context_),
                    builder_.CreateStructGEP(status_type, suspension_status_, 0));
                builder_.CreateCondBr(suspended, keep_owner, release_owner);
            } else {
                builder_.CreateBr(release_owner);
            }
            builder_.SetInsertPoint(keep_owner);
            builder_.CreateCall(
                module_.getFunction("ryo_rt_continuation_owner_keep"), { continuation_owner_ });
            builder_.CreateBr(finish_owner);
            builder_.SetInsertPoint(release_owner);
            builder_.CreateCall(
                module_.getFunction("ryo_rt_continuation_owner_release"), { continuation_owner_ });
            builder_.CreateBr(finish_owner);
            builder_.SetInsertPoint(finish_owner);
            builder_.CreateCall(
                module_.getFunction("ryo_rt_continuation_owner_leave"), { continuation_owner_ });
        }
        if (current_sret_ != nullptr) {
            builder_.CreateStore(returned_value, current_sret_);
            builder_.CreateRetVoid();
        } else if (current_function_->getReturnType()->isVoidTy()) {
            builder_.CreateRetVoid();
        } else {
            builder_.CreateRet(coerce(returned_value, current_function_->getReturnType()));
        }
        current_mir_ = nullptr;
        current_function_ = nullptr;
        current_sret_ = nullptr;
        effect_context_slot_ = nullptr;
        continuation_frame_ = nullptr;
        suspension_status_ = nullptr;
        continuation_owner_ = nullptr;
        continuation_owner_anchor_ = nullptr;
        continuation_owner_function_ = nullptr;
        return;
    } else {
        continuation_frame_ = nullptr;
    }
    std::unordered_map<BlockId, BasicBlock *> predecessors;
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
            if (const auto found = value_slots_.find(parameter.value); found != value_slots_.end())
                builder_.CreateStore(values_.at(parameter.value), found->second);
        for (const auto &instruction : block.instructions)
            lower_instruction(instruction);
        predecessors.emplace(block.id, builder_.GetInsertBlock());
        if (!block.terminator.has_value())
            builder_.CreateUnreachable();
        else
            lower_terminator(*block.terminator);
    }
    add_phi_incoming(function, predecessors);
    current_mir_ = nullptr;
    current_sret_ = nullptr;
    effect_context_slot_ = nullptr;
    continuation_frame_ = nullptr;
    suspension_status_ = nullptr;
    continuation_owner_ = nullptr;
    continuation_owner_anchor_ = nullptr;
    continuation_owner_function_ = nullptr;
}

void LlvmBackend::lower_continuation(const MirFunction &function)
{
    builder_.SetCurrentDebugLocation(DebugLoc());
    auto *callback = continuation_functions_.at(function.id);
    current_mir_ = &function;
    current_source_span_ = { };
    current_function_ = callback;
    current_sret_ = nullptr;
    lowering_continuation_ = true;
    continuation_owner_ = nullptr;
    continuation_owner_anchor_ = nullptr;
    continuation_owner_function_ = nullptr;
    continuation_allocation_site_ = 0;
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
                handle_frame_indices_.emplace(
                    instruction.handler_scope.value_or(instruction.id), handle_index++);
            if (instruction.opcode == MirOpcode::HandleEnd)
                handle_end_blocks_.emplace(
                    instruction.handler_scope.value_or(instruction.id), block.id);
        }
    for (const auto &point : function.continuation_points)
        current_points_.emplace(point.instruction, &point);
    auto *entry = BasicBlock::Create(context_, "entry", callback);
    builder_.SetInsertPoint(entry);
    // Materialize non-live roots locally so all lowered blocks have a valid
    // address. Roots that cross a suspension are replaced with their frame
    // pointers below, while globals continue to use the module global.
    create_slots(function);
    builder_.SetInsertPoint(entry);
    auto *pointer = PointerType::getUnqual(context_);
    auto *site_type = ArrayType::get(pointer, 2);
    auto *frame_field = builder_.CreateInBoundsGEP(
        site_type, callback->getArg(0), { builder_.getInt32(0), builder_.getInt32(0) });
    continuation_frame_ = builder_.CreateLoad(pointer, frame_field);
    auto *frame_type = continuation_frame_types_.at(function.id);
    const auto load_frame = [&](std::size_t index) -> Value * {
        auto *field = builder_.CreateInBoundsGEP(frame_type, continuation_frame_,
            { builder_.getInt32(0), builder_.getInt32(static_cast<unsigned>(index)) });
        return builder_.CreateLoad(pointer, field);
    };
    if (function.requires_persistent_continuation) {
        continuation_owner_ = load_frame(5);
        continuation_owner_anchor_ = builder_.CreateCall(
            module_.getFunction("ryo_rt_continuation_owner_enter"), { continuation_owner_ });
        continuation_owner_function_ = callback;
    }
    caller_metadata_ = program_.test_mode && function_abis_.at(function.id).caller_metadata
        ? load_frame(frame_type->getNumElements() - 1)
        : nullptr;
    effect_context_slot_ = load_frame(0);
    suspension_status_ = load_frame(3);
    const auto &frame_slots = continuation_frame_slots_.at(function.id);
    for (std::size_t index = 0; index < frame_slots.size(); ++index)
        slots_[frame_slots[index]] = load_frame(6 + index);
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
    std::unordered_map<NodeId, const MirInstruction *> continuation_instructions;
    continuation_instructions.reserve(function.continuation_points.size());
    for (const auto &block : function.blocks)
        for (const auto &instruction : block.instructions)
            if (instruction.result.has_value())
                continuation_instructions.emplace(instruction.id, &instruction);
    for (const auto &[id, type] : value_type_ids_) {
        const auto found = std::lower_bound(live_values.begin(), live_values.end(), id);
        if (found != live_values.end() && *found == id) {
            value_slots_.emplace(id,
                load_frame(6 + frame_slots.size()
                    + static_cast<std::size_t>(found - live_values.begin())));
        } else {
            auto *value_type = argument_type(type);
            value_slots_.emplace(id,
                create_alloca(value_type,
                    module_.getDataLayout().getABITypeAlign(value_type).value(),
                    "continuation.local." + std::to_string(id)));
        }
    }
    const auto handle_base = 6 + frame_slots.size() + live_values.size();
    for (const auto &[scope, index] : handle_frame_indices_) {
        active_effect_contexts_.emplace(scope, load_frame(handle_base + 4 * index));
        saved_effect_contexts_.emplace(scope, load_frame(handle_base + 4 * index + 1));
        handle_results_.emplace(scope, load_frame(handle_base + 4 * index + 2));
        handle_context_slots_.emplace(scope, load_frame(handle_base + 4 * index + 3));
    }
    for (const auto &block : function.blocks)
        blocks_.emplace(block.id,
            BasicBlock::Create(context_, "resume.bb" + std::to_string(block.id), callback));
    auto *state_field = builder_.CreateInBoundsGEP(
        site_type, callback->getArg(0), { builder_.getInt32(0), builder_.getInt32(1) });
    auto *state_pointer = builder_.CreateLoad(pointer, state_field);
    auto *state = builder_.CreatePtrToInt(state_pointer, Type::getInt32Ty(context_));
    // Resume arguments always point to result storage. A null argument marks
    // the initial invocation and enters the same body through its normal entry.
    continuation_initial_ = builder_.CreateICmpEQ(
        callback->getArg(1), ConstantPointerNull::get(pointer), "initial.invocation");
    auto *normal_dispatch = BasicBlock::Create(context_, "normal.dispatch", callback);
    auto *resume_dispatch = BasicBlock::Create(context_, "resume.dispatch", callback);
    auto *cancel_dispatch = BasicBlock::Create(context_, "cancel.dispatch", callback);
    auto *mode_cancel = builder_.CreateICmpEQ(callback->getArg(4), builder_.getInt8(1));
    builder_.CreateCondBr(mode_cancel, cancel_dispatch, normal_dispatch);
    builder_.SetInsertPoint(normal_dispatch);
    builder_.CreateCondBr(
        continuation_initial_, blocks_.at(function.blocks.front().id), resume_dispatch);
    builder_.SetInsertPoint(cancel_dispatch);
    auto *status_type = StructType::get(builder_.getInt1Ty(), pointer, builder_.getInt1Ty());
    builder_.CreateStore(
        builder_.getFalse(), builder_.CreateStructGEP(status_type, suspension_status_, 0));
    builder_.CreateStore(
        builder_.getTrue(), builder_.CreateStructGEP(status_type, suspension_status_, 2));
    if (function.unwind_entry) {
        builder_.CreateStore(builder_.CreateLoad(pointer,
                                 builder_.CreateStructGEP(status_type, suspension_status_, 1)),
            slots_.at(*function.unwind_target));
        builder_.CreateStore(ConstantPointerNull::get(pointer), slots_.at(*function.unwind_result));
        builder_.CreateStore(builder_.getInt64(0), slots_.at(*function.unwind_result_size));
        builder_.CreateBr(blocks_.at(*function.unwind_entry));
    } else {
        leave_continuation_owner(false, false);
        builder_.CreateRetVoid();
    }
    builder_.SetInsertPoint(resume_dispatch);
    auto *invalid = BasicBlock::Create(context_, "invalid", callback);
    auto *dispatch = builder_.CreateSwitch(
        state, invalid, static_cast<unsigned>(function.continuation_points.size()));
    builder_.SetInsertPoint(invalid);
    builder_.CreateUnreachable();
    for (const auto &point : function.continuation_points) {
        auto *start = BasicBlock::Create(context_, "resume.start", callback);
        dispatch->addCase(builder_.getInt32(point.resume_block), start);
        builder_.SetInsertPoint(start);
        const auto instruction = continuation_instructions.find(point.instruction);
        if (instruction != continuation_instructions.end()) {
            if (instruction->second->opcode == MirOpcode::HandleEnd) {
                const auto scope
                    = instruction->second->handler_scope.value_or(instruction->second->id);
                builder_.CreateStore(builder_.CreateLoad(pointer, saved_effect_contexts_.at(scope)),
                    effect_context_slot_);
            }
            auto *destination = value_slots_.at(*instruction->second->result);
            auto *type = argument_type(instruction->second->type);
            builder_.CreateStore(builder_.CreateLoad(type, callback->getArg(1)), destination);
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
    continuation_owner_ = nullptr;
    continuation_owner_anchor_ = nullptr;
    continuation_owner_function_ = nullptr;
    lowering_continuation_ = false;
    continuation_initial_ = nullptr;
}

void LlvmBackend::propagate_suspension()
{
    if (current_mir_->unwind_entry) {
        auto *pointer = PointerType::getUnqual(context_);
        auto *status_type = StructType::get(builder_.getInt1Ty(), pointer, builder_.getInt1Ty());
        auto *target = builder_.CreateLoad(
            pointer, builder_.CreateStructGEP(status_type, suspension_status_, 1));
        builder_.CreateStore(target, slots_.at(*current_mir_->unwind_target));
        builder_.CreateStore(
            ConstantPointerNull::get(pointer), slots_.at(*current_mir_->unwind_result));
        builder_.CreateStore(
            builder_.getFalse(), builder_.CreateStructGEP(status_type, suspension_status_, 0));
        builder_.CreateBr(blocks_.at(*current_mir_->unwind_entry));
        return;
    }
    route_suspension();
}

void LlvmBackend::route_suspension()
{
    auto *pointer = PointerType::getUnqual(context_);
    auto *status_type
        = StructType::get(Type::getInt1Ty(context_), pointer, Type::getInt1Ty(context_));
    auto *scope_field = builder_.CreateStructGEP(status_type, suspension_status_, 1);
    auto *target = builder_.CreateLoad(pointer, scope_field);
    for (const auto &[scope, block] : handle_end_blocks_) {
        const auto found = handle_context_slots_.find(scope);
        if (found == handle_context_slots_.end())
            continue;
        auto *context = builder_.CreateLoad(pointer, found->second);
        auto *match
            = builder_.CreateAnd(builder_.CreateICmpNE(context, ConstantPointerNull::get(pointer)),
                builder_.CreateICmpEQ(target, context));
        auto *next = BasicBlock::Create(context_, "effect.unwind.next", current_function_);
        builder_.CreateCondBr(match, blocks_.at(block), next);
        builder_.SetInsertPoint(next);
    }
    if (lowering_continuation_ || current_sret_ != nullptr
        || current_function_->getReturnType()->isVoidTy()) {
        if (lowering_continuation_)
            leave_continuation_owner(false, true);
        builder_.CreateRetVoid();
    } else {
        builder_.CreateRet(undef(current_function_->getReturnType()));
    }
}

Value *LlvmBackend::continuation_site(const MirContinuationPoint &point)
{
    auto *pointer = PointerType::getUnqual(context_);
    auto *site_type = ArrayType::get(pointer, 2);
    auto *site = create_alloca(
        site_type, module_.getDataLayout().getABITypeAlign(pointer).value(), "continuation.site");
    auto *frame = builder_.CreateInBoundsGEP(
        site_type, site, { builder_.getInt32(0), builder_.getInt32(0) });
    auto *state = builder_.CreateInBoundsGEP(
        site_type, site, { builder_.getInt32(0), builder_.getInt32(1) });
    builder_.CreateStore(continuation_frame_, frame);
    builder_.CreateStore(
        builder_.CreateIntToPtr(builder_.getInt32(point.resume_block), pointer), state);
    return site;
}

} // namespace ryo::compiler
