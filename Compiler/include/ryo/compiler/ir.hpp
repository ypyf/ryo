#pragma once

#include <ryo/compiler/diagnostics.hpp>

#include <ryo/compiler/type_constraints.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include <ryo/compiler/big_int.hpp>
#include <ryo/compiler/hir.hpp>
#include <ryo/compiler/parser.hpp>
#include <ryo/compiler/scalar_operator.hpp>
#include <ryo/compiler/source_bindings.hpp>
#include <ryo/compiler/type_layout.hpp>

namespace ryo::compiler {

using NodeId = std::uint32_t;
using SlotId = std::uint32_t;
using ScopeId = std::uint32_t;
using LifetimeId = std::uint32_t;

using ValueId = std::uint32_t;
using BlockId = std::uint32_t;
using EdgeId = std::uint32_t;

enum class HIRValueCategory {
    Value,
    Location,
    Never,
};

struct HIRLocationRoot {
    enum class Kind { Local, Parameter, Receiver, Temporary, Indirect, Global } kind = Kind::Local;
    std::optional<DeclarationId> declaration;
    std::optional<NodeId> initializer;
    std::optional<NodeId> pointer_value;
};

struct HIRLocationProjection {
    enum class Kind { Field, EnumPayload, Index, TupleElement } kind = Kind::Field;
    DeclarationId declaration = 0;
    std::optional<NodeId> index;
};

struct HIRLocationPath {
    HIRLocationRoot root;
    std::vector<HIRLocationProjection> projections;
    TypeId root_type = 0;
    TypeId result_type = 0;
    bool read_only = false;
};

struct HIRArgument {
    NodeId value = 0;
    TypeId parameter_type = 0;
};

struct HIRCallTarget {
    enum class Kind { Function, Interface } kind = Kind::Function;
    std::optional<HIRInterfaceCall> interface_call;
    FunctionId function = 0;
    std::vector<GenericArgument> arguments;
};

enum class HIRPropertyProjection {
    ArrayLength,
    SliceLength,
    SlicePointer,
};

enum class HIRExpressionKind {
    Constant,
    Integer,
    Bytes,
    FunctionAddress,
    IndirectCall,
    Boolean,
    Null,
    Read,
    ConstructStruct,
    ConstructArray,
    ConstructTuple,
    ConstructEnum,
    Call,
    Perform,
    Handle,
    Catch,
    Block,
    Resume,
    Convert,
    AlignCast,
    ArrayToSlice,
    AddressOf,
    Dereference,
    Index,
    SliceConstruct,
    SliceRange,
    PropertyProjection,
    TypeSize,
    TypeAlignment,
    Unary,
    Binary,
    Panic,
};

enum class HIRStatementKind {
    Local,
    Assignment,
    Expression,
    Defer,
    Block,
    If,
    While,
    CompileTimeExpansion,
    Switch,
    Break,
    Continue,
    Return,
    Complete,
};

enum class HIRIntrinsic {
    Panic,
};

enum class HIRDeclarationKind {
    Type,
    Function,
    Value,
    Field,
    Variant,
    Parameter,
    Local,
    Global,
};

struct HIRDeclaration {
    DeclarationId id = 0;
    HIRDeclarationKind kind = HIRDeclarationKind::Local;
    std::string name;
    std::size_t file_index = 0;
    std::optional<DeclarationId> parent;
    TypeId type = 0;
    SourceSpan span;
    bool read_only = false;
    std::optional<std::uint64_t> declared_alignment = std::nullopt;
};

struct HIRParameter {
    DeclarationId declaration = 0;
    std::string name;
    TypeId type = 0;
    SourceSpan span;
};

struct HandlerBinding {
    // Checked coverage distinguishes complete handling from a partial catch,
    // including when an indirect call exposes only an effect-level bound.
    enum class Coverage { Effect, Operation };
    struct Operation {
        std::string name;
        FunctionId function = 0;
        std::vector<GenericArgument> arguments;
        std::size_t operation_parameter_count = 0;
        std::vector<GenericArgument> operation_arguments;
        std::size_t entry = 0;
        bool dereference_receiver = false;
        TypeId receiver_type = 0;
    };
    TypeId effect_type = 0;
    std::vector<Operation> operations;
    Coverage coverage = Coverage::Effect;
};

struct ResolvedHandlerSelection {
    struct Operation {
        std::string name;
        std::size_t dispatch = 0;
        bool address_receiver = false;
        TypeId receiver_type = 0;
    };
    TypeId effect = 0;
    std::vector<Operation> operations;
};

struct ErrorPattern {
    HandlerBinding::Coverage coverage = HandlerBinding::Coverage::Operation;
    TypeId effect_type = 0;
    std::string operation;
    // A wildcard clause accepts every generic instantiation of the operation.
    std::optional<std::vector<GenericArgument>> arguments;
};

struct HIRCatchClause {
    ErrorPattern pattern;
    std::vector<HIRParameter> parameters;
    NodeId body = 0;
};

struct HIRExpression {
    std::vector<DeclarationId> captures = { };
    NodeId id = 0;
    SourceSpan span = { };
    HIRExpressionKind kind = HIRExpressionKind::Read;
    TypeId type = 0;
    HIRValueCategory category = HIRValueCategory::Value;
    ScalarOperator scalar_operator = ScalarOperator::None;
    std::string literal = { };
    std::optional<BigInt> integer_value = std::nullopt;
    std::optional<std::vector<std::uint64_t>> floating_value = std::nullopt;
    std::optional<ConstantExpression> constant = std::nullopt;
    std::string operation = { };
    std::optional<DeclarationId> declaration = std::nullopt;
    std::optional<HIRCallTarget> resolved_call = std::nullopt;
    std::optional<HIRIntrinsic> intrinsic = std::nullopt;
    std::optional<HIRPropertyProjection> property_projection = std::nullopt;
    std::optional<NodeId> receiver = std::nullopt;
    std::optional<NodeId> operand = std::nullopt;
    std::optional<NodeId> index = std::nullopt;
    std::optional<std::size_t> tuple_index = std::nullopt;
    bool call_argument_expansion = false;
    std::optional<NodeId> left = std::nullopt;
    std::optional<NodeId> right = std::nullopt;
    std::vector<HIRArgument> arguments = { };
    std::optional<NodeId> handler_entry = std::nullopt;
    std::vector<HandlerBinding> handler_bindings = { };
    std::vector<HIRCatchClause> catch_clauses = { };
    std::vector<NodeId> body = { };
    std::vector<GenericArgument> effect_operation_arguments = { };
    std::optional<std::string> effect_operation = std::nullopt;
    std::optional<TypeId> effect_type = std::nullopt;
    std::optional<TypeId> continuation_result_type = std::nullopt;
    std::vector<std::pair<DeclarationId, NodeId>> field_values = { };
    std::optional<DeclarationId> variant = std::nullopt;
    std::optional<TypeId> layout_type = std::nullopt;
    std::optional<HIRLocationPath> location = std::nullopt;
};

struct HIRSwitchCase {
    DeclarationId variant = 0;
    std::optional<NodeId> value;
    std::optional<HIRParameter> binding;
    bool discard_payload = false;
    bool is_default = false;
    std::vector<NodeId> body;
};

struct HIRCompileTimeExpansionIteration {
    std::optional<HIRParameter> item;
    std::optional<NodeId> item_value;
    std::vector<NodeId> body;
};

struct HIRStatement {
    NodeId id = 0;
    SourceSpan span;
    HIRStatementKind kind = HIRStatementKind::Expression;
    bool is_if_case = false;
    bool is_initialization = false;
    ScalarOperator assignment_operator = ScalarOperator::None;
    std::string name;
    // A While with no condition repeats until an explicit control transfer.
    std::optional<NodeId> expression;
    std::optional<NodeId> second_expression;
    std::optional<HIRParameter> binding;
    std::optional<HIRParameter> expansion_input;
    std::vector<NodeId> body;
    std::vector<NodeId> else_body;
    std::vector<HIRSwitchCase> cases;
    std::vector<HIRCompileTimeExpansionIteration> expansion;
};

struct HIRFunction {
    bool closure = false;
    std::vector<HIRParameter> captures;
    FunctionId id = 0;
    DeclarationId declaration = 0;
    std::size_t file_index = 0;
    std::string name;
    std::vector<GenericParameter> generic_parameters;
    ConstraintSet constraints;
    std::optional<HIRParameter> receiver;
    std::vector<HIRParameter> parameters;
    TypeId return_type = 0;
    std::vector<TypeId> effect_bounds;
    std::vector<NodeId> body;
    bool is_private = false;
    InlinePolicy inline_policy = InlinePolicy::Default;
    FunctionRole role = FunctionRole::Ordinary;
    std::optional<TestOrigin> test_origin;
    std::optional<std::string> external_symbol;
    std::optional<std::string> export_symbol;
    bool external_c_abi = false;
    bool c_variadic = false;
    SourceSpan span;
};

// Semantic validity regions are independent of name visibility and allocation.
struct ObjectLifetime {
    enum class Kind { Static, Lexical, FullExpression } kind = Kind::Lexical;
    std::optional<LifetimeId> parent;
    SourceSpan span;
};

struct HIRObjectLifetimes {
    std::vector<ObjectLifetime> regions;
    std::unordered_map<DeclarationId, LifetimeId> declarations;
    std::unordered_map<NodeId, LifetimeId> expressions;
    std::unordered_map<NodeId, LifetimeId> temporaries;
    std::unordered_map<NodeId, DeclarationId> global_temporaries;
};

struct HIRProgram {
    InterfaceInstances instances;
    HIRTypeTable types;
    std::vector<HIRDeclaration> declarations;
    std::vector<HIRFunction> functions;
    std::vector<HIRExpression> expressions;
    std::vector<HIRStatement> statements;
    HIRObjectLifetimes lifetimes;
    bool test_mode = false;
};

enum class MirDeclarationKind {
    Type,
    Function,
    Value,
    Field,
    Variant,
    Parameter,
    Local,
    Global,
};

struct MirDeclaration {
    DeclarationId id = 0;
    MirDeclarationKind kind = MirDeclarationKind::Local;
    std::string name;
    std::size_t file_index = 0;
    std::optional<DeclarationId> parent;
    TypeId type = 0;
    SourceSpan span;
    bool read_only = false;
    std::optional<std::uint64_t> declared_alignment = std::nullopt;
};

struct HIRVerificationResult;

class VerifiedHIR {
public:
    [[nodiscard]] const HIRProgram &program() const { return program_; }

private:
    explicit VerifiedHIR(HIRProgram program)
        : program_(std::move(program))
    {
    }
    HIRProgram program_;
    friend HIRVerificationResult verify_hir(const HIRProgram &program);
};

enum class LocationRootKind {
    Parameter,
    Local,
    Temporary,
    ReturnSlot,
    Indirect,
    Global,
};

struct LocationProjection {
    enum class Kind {
        Field,
        EnumPayload,
        Index,
        TupleElement,
    } kind = Kind::Field;
    NodeId declaration = 0;
    std::optional<ValueId> index;
    bool operator==(const LocationProjection &) const = default;
};

struct MirSlot {
    SlotId id = 0;
    LocationRootKind root_kind = LocationRootKind::Local;
    NodeId root_declaration = 0;
    TypeId type = 0;
    std::vector<LocationProjection> projections = { };
    std::uint32_t scope_depth = 0;
    ScopeId scope = 0;
    std::optional<LifetimeId> lifetime = std::nullopt;
    std::optional<ValueId> pointer_value = std::nullopt;
    SourceSpan span = { };
    bool read_only = false;
    std::optional<std::uint64_t> declared_alignment = std::nullopt;
};

enum class MirOpcode {
    CallerLocation,
    CleanupTest,
    CleanupEnter,
    Constant,
    FunctionAddress,
    IndirectCall,
    Null,
    Read,
    Initialize,
    Assign,
    AddressOf,
    TypeSize,
    TypeAlignment,
    ConstructStruct,
    ConstructArray,
    ConstructTuple,
    ConstructEnum,
    Call,
    Perform,
    HandleBegin,
    Catch,
    HandleEnd,
    Resume,
    ErrorTraceStart,
    DiagnosticFormat,
    ErrorTracePrint,
    ErrorTraceClear,
    Unary,
    Binary,
    Convert,
    AlignCast,
    ArrayToSlice,
    SliceConstruct,
    SliceRange,
    PropertyProjection,
};

struct MirUninitializedConstant { };
using MirConstant = std::variant<ConstantExpression, MirUninitializedConstant>;

struct MirCatchClause {
    ErrorPattern pattern;
    BlockId target = 0;
};

struct MirInstruction {
    NodeId id = 0;
    ScopeId scope = 0;
    MirOpcode opcode = MirOpcode::Constant;
    ScalarOperator scalar_operator = ScalarOperator::None;
    std::optional<ValueId> result = std::nullopt;
    std::optional<SlotId> destination = std::nullopt;
    TypeId type = 0;
    std::vector<ValueId> operands = { };
    std::vector<SlotId> slots = { };
    std::vector<DeclarationId> members = { };
    std::optional<FunctionId> callee = std::nullopt;
    // A direct call produced from a known closure value keeps the original
    // function value here so the backend can pass its captured environment.
    std::optional<ValueId> closure_value = std::nullopt;
    std::optional<HIRInterfaceCall> interface_call = std::nullopt;
    std::vector<GenericArgument> generic_arguments = { };
    // Type operands are used by type-level intrinsics such as sizeof/alignof.
    std::vector<TypeId> type_operands = { };
    std::optional<std::string> effect_operation = std::nullopt;
    std::optional<TypeId> effect_type = std::nullopt;
    std::optional<FunctionId> static_handler = std::nullopt;
    std::optional<TypeId> continuation_result_type = std::nullopt;
    std::optional<NodeId> handler_scope = std::nullopt;
    std::vector<HandlerBinding> handler_bindings = { };
    // Lexical delimiters active at this operation, including deferred calls.
    std::vector<NodeId> handler_scopes = { };
    std::vector<MirCatchClause> catch_clauses = { };
    std::optional<NodeId> variant = std::nullopt;
    std::optional<TypeId> diagnostic_type = std::nullopt;
    bool diagnostic_stderr = false;
    std::optional<HIRPropertyProjection> property_projection = std::nullopt;
    std::optional<BigInt> integer_value = std::nullopt;
    std::optional<std::vector<std::uint64_t>> floating_value = std::nullopt;
    std::optional<MirConstant> constant = std::nullopt;
    std::string text = { };
    std::string source_location = { };
    SourceSpan span = { };
};

enum class MirTerminatorKind {
    Branch,
    ConditionalBranch,
    Switch,
    Panic,
    Return,
    Unwind,
    Abort,
    Unreachable,
};

enum class MirEdgeKind {
    Normal,
    True,
    False,
    Variant,
    LoopBack,
    Break,
    Continue,
    Return,
    Abort,
};

struct MirEdge {
    enum class Likelihood {
        Unspecified,
        Likely,
        Unlikely,
    };
    EdgeId id = 0;
    BlockId target = 0;
    MirEdgeKind kind = MirEdgeKind::Normal;
    std::optional<DeclarationId> variant = std::nullopt;
    std::vector<ValueId> arguments = { };
    SourceSpan span = { };
    Likelihood likelihood = Likelihood::Unspecified;
};

struct MirTerminator {
    MirTerminatorKind kind = MirTerminatorKind::Unreachable;
    std::vector<ValueId> operands = { };
    std::vector<MirEdge> successors = { };
    SourceSpan span = { };
};

struct MirBlock {
    BlockId id = 0;
    std::uint32_t scope_depth = 0;
    bool effect_completion_entry = false;
    SourceSpan span = { };
    struct Parameter {
        ValueId value = 0;
        TypeId type = 0;
    };
    std::vector<Parameter> parameters = { };
    std::vector<MirInstruction> instructions = { };
    std::optional<MirTerminator> terminator = std::nullopt;
};

struct MirPointerFact {
    ValueId value = 0;
    std::optional<SlotId> target;
    bool proven = false;
    std::string message;
    SourceSpan span;
};

struct MirContinuationPoint {
    NodeId instruction = 0;
    BlockId resume_block = 0;
    std::vector<ValueId> live_values;
    std::vector<TypeId> frame_types;
    std::vector<SlotId> live_slots;
    std::vector<TypeId> slot_types;
    std::vector<TypeId> effects;
};

struct MirScope {
    ScopeId id = 0;
    std::optional<ScopeId> parent;
};

struct MirCleanup {
    SlotId pending = 0;
    ScopeId scope = 0;
    std::vector<NodeId> handler_scopes;
    bool panic = false;
    // All exits share the same argument slots and concrete call signature.
    // Error lowering uses the first invocation as its recipe.
    std::vector<NodeId> actions;
    std::vector<SlotId> arguments;
};

struct MirFunction {
    bool closure = false;
    std::vector<SlotId> captures;
    FunctionId id = 0;
    DeclarationId declaration = 0;
    std::string name;
    InlinePolicy inline_policy = InlinePolicy::Default;
    FunctionRole role = FunctionRole::Ordinary;
    std::optional<TestOrigin> test_origin;
    std::optional<std::string> external_symbol;
    std::optional<std::string> export_symbol;
    bool external_c_abi = false;
    bool c_variadic = false;
    bool has_continuation = false;
    bool requires_persistent_continuation = false;
    bool requires_effect_context = false;
    std::vector<GenericParameter> generic_parameters;
    ConstraintSet constraints;
    std::size_t file_index = 0;
    TypeId return_type = 0;
    // Present after error lowering when the ABI returns an explicit result.
    std::optional<TypeId> logical_return_type;
    std::vector<TypeId> effect_bounds;
    std::vector<SlotId> parameter_slots;
    std::vector<MirScope> scopes;
    std::vector<MirSlot> slots;
    std::vector<MirBlock> blocks;
    std::vector<MirPointerFact> pointer_facts;
    std::vector<MirContinuationPoint> continuation_points;
    std::vector<MirCleanup> cleanups;
    std::optional<BlockId> unwind_entry;
    std::optional<SlotId> unwind_target;
    std::optional<SlotId> unwind_result;
    std::optional<SlotId> unwind_result_size;
};

struct MirProgram {
    InterfaceInstances instances;
    HIRTypeTable types;
    std::vector<MirDeclaration> declarations;
    std::vector<MirFunction> functions;
    std::vector<ObjectLifetime> lifetimes;
    bool test_mode = false;
    bool debug_info = false;
    std::string source_directory;
    // Diagnostic text is established by the driver, keyed by source file and
    // byte offset so generated checks can reuse the original source mapping.
    struct SourceLocation {
        std::string file;
        unsigned line = 0;
        unsigned column = 0;
        std::string text;
    };
    std::map<std::pair<std::size_t, std::size_t>, SourceLocation> source_locations;
    struct ErrorResult {
        TypeId value;
        DeclarationId success;
        DeclarationId error;
    };
    std::map<TypeId, ErrorResult> error_results;
    // Indexed by the logical type for internal function-value ABI lookup.
    std::map<TypeId, TypeId> error_result_types;

    [[nodiscard]] std::optional<TypeId> error_result_for(TypeId value) const
    {
        const auto found = error_result_types.find(value);
        return found == error_result_types.end() ? std::nullopt : std::optional { found->second };
    }
};

[[nodiscard]] std::vector<DiagnosticRecord> collect_monomorphized_mir(MirProgram &program);

[[nodiscard]] bool is_deferred_operation(
    const HIRTypeTable &types, TypeId effect, std::string_view operation);

// Specializes proved tail-resuming providers before continuation construction.
void simplify_mir_effects(MirProgram &program);

// Converts nonresumable errors and catches to explicit values and control flow.
void lower_mir_errors(MirProgram &program);

// Computes the SSA values and storage roots that must survive each potentially
// suspending effect operation or effectful call.
void analyze_mir_continuations(MirProgram &program);

enum class MirDumpStage {
    Initial,
    Verified,
};

struct MirVerificationResult {
    std::vector<DiagnosticRecord> diagnostics;

    [[nodiscard]] bool valid() const { return diagnostics.empty(); }
};

struct ResolvedExpression {
    const FieldDecl *positional_field = nullptr;
    std::optional<std::size_t> tuple_index;
    bool indirect_call = false;
    const Expr *applied_reference = nullptr;
    std::optional<ConstantExpression> constant;
    bool evaluate_constant_base = false;
    enum class MethodBase {
        None,
        Value,
        Address,
    } method_base = MethodBase::None;
    const FuncDecl *function = nullptr;
    std::optional<HIRIntrinsic> intrinsic;
    const VarDecl *global = nullptr;
    const VarDecl *constant_binding = nullptr;
    std::optional<HIRInterfaceCall> interface_call;
    const VariantDecl *variant = nullptr;
    const TypeDecl *type = nullptr;
    std::optional<HIRPropertyProjection> property_projection;
    std::size_t property_base_dereferences = 0;
    std::vector<const FieldDecl *> fields;
};

struct EffectOperationCall {
    TypeId effect_type = 0;
    std::string operation;
    std::vector<GenericArgument> arguments;
};

struct EffectOperationUse {
    TypeId effect = 0;
    std::string operation;
    std::optional<std::size_t> arity;
    std::vector<GenericArgument> arguments;
    bool operator==(const EffectOperationUse &) const = default;
};
using EffectOperationUses = std::vector<EffectOperationUse>;

struct CheckedHandlerScope {
    bool addressed_entry = false;
    bool read_only_entry = false;
    std::vector<ResolvedHandlerSelection> bindings;
};

struct CheckedVariadicCall {
    std::size_t fixed_count = 0;
    std::vector<TypeId> element_types;
};

struct CheckedCallArgument {
    const Expr *expression = nullptr;
    std::optional<std::size_t> tuple_index;
    TypeId type = 0;
    std::optional<TypeId> conversion;
    const Parameter *pack_parameter = nullptr;
};

struct CheckedFunctionInstanceCall {
    std::size_t instance = 0;
    std::vector<GenericArgument> arguments;
};

struct InferredEffectBounds {
    std::vector<TypeId> uses;

    [[nodiscard]] bool empty() const { return uses.empty(); }
    auto operator==(const InferredEffectBounds &) const -> bool = default;
};

struct CheckedExpressions;
struct CheckedCatchScope;

struct CheckedCompileTimeExpansionIteration {
    TypeId item_type = 0;
    std::shared_ptr<CheckedExpressions> body;
};

struct CheckedExpressions {
    struct Closure {
        std::vector<TypeId> effects;
        std::vector<std::string> captures;
        std::vector<GenericParameter> parameters;
    };
    std::unordered_map<const Expr *, Closure> closures;
    std::unordered_map<const VarDecl *, TypeId> global_types;
    std::unordered_map<const TypeDecl *, std::optional<std::uint64_t>> declaration_alignments;
    std::unordered_map<const TypeDecl *, std::shared_ptr<const ConstantExpression>>
        declaration_alignment_expressions;
    std::unordered_map<const FieldDecl *, std::optional<std::uint64_t>> field_alignments;
    std::unordered_map<const FieldDecl *, std::shared_ptr<const ConstantExpression>>
        field_alignment_expressions;
    std::unordered_map<const VarDecl *, std::optional<std::uint64_t>> object_alignments;
    std::vector<const VarDecl *> global_initialization_order;
    std::optional<FunctionId> global_initializer;
    std::unordered_map<const VarDecl *, TypeId> constant_binding_types;
    std::unordered_map<const VarDecl *, ConstantExpression> constant_binding_values;
    std::unordered_map<const Expr *, ScalarOperator> scalar_operators;
    std::unordered_map<const Stmt *, ScalarOperator> assignment_operators;
    // A null body eliminates the statement. An absent entry retains runtime control flow.
    std::unordered_map<const Stmt *, const std::vector<StmtPtr> *> selected_branches;
    std::unordered_map<const Stmt *, std::pair<const EnumPattern *, ConstantExpression>>
        selected_payloads;
    std::unordered_set<const Stmt *> unconditional_loops;
    std::unordered_set<const Stmt *> loops_with_break;
    std::unordered_set<const FuncDecl *> deferred_functions;
    std::unordered_map<const Expr *, TypeId> expression_types;
    std::unordered_map<const std::vector<StmtPtr> *, TypeId> block_types;
    std::unordered_map<const Expr *, std::optional<ConstantExpression>> constant_expressions;
    std::unordered_map<const Expr *, std::vector<GenericArgument>> expression_generic_arguments;
    std::unordered_map<const Expr *, TypeId> implicit_conversions;
    std::unordered_map<const Expr *, TypeId> implicit_conversion_sources;
    std::unordered_map<const Expr *, ResolvedExpression> resolved_expressions;
    std::unordered_map<const EnumPattern *, const VariantDecl *> resolved_patterns;
    std::unordered_map<const EnumPattern *, TypeId> resolved_pattern_payloads;
    std::unordered_map<const SwitchCase *, ConstantExpression> switch_case_values;
    std::unordered_map<const VariantDecl *, ConstantExpression> enum_variant_values;
    std::unordered_map<const Expr *, EffectOperationCall> effect_calls;
    std::unordered_map<std::variant<const TypeExpr *, const ConstraintExpr *>, TypeId>
        checked_type_expressions;
    std::unordered_map<const Parameter *, TypeId> parameter_value_types;
    std::unordered_map<const Parameter *, std::vector<TypeId>> parameter_packs;
    std::unordered_map<const Expr *, const Parameter *> pack_references;
    std::unordered_map<const Expr *, CheckedVariadicCall> variadic_calls;
    std::unordered_map<const Expr *, std::vector<CheckedCallArgument>> call_arguments;
    std::unordered_map<const Expr *, CheckedFunctionInstanceCall> function_instances;
    std::unordered_map<const FuncDecl *, InferredEffectBounds> inferred_function_effect_bounds;
    std::unordered_map<const Expr *, HIRValueCategory> expression_categories;
    std::unordered_map<const Expr *, std::shared_ptr<CheckedHandlerScope>> handler_selections;
    std::unordered_map<const Expr *, std::shared_ptr<CheckedCatchScope>> catch_scopes;
    std::unordered_map<const Stmt *, std::vector<CheckedCompileTimeExpansionIteration>>
        compile_time_expansions;
};

struct CheckedCatchDispatch {
    std::vector<std::string> parameter_names;
    std::vector<TypeId> parameter_types;
    const CatchClause *clause = nullptr;
};

struct CheckedCatchBinding {
    TypeId effect_type = 0;
    std::string operation;
    std::size_t dispatch = 0;
    std::vector<GenericArgument> operation_arguments;
    HandlerBinding::Coverage coverage = HandlerBinding::Coverage::Operation;
};

struct CheckedCatchScope {
    std::vector<CheckedCatchBinding> bindings;
    // Published after the body is checked, before late wildcard dispatches.
    const CatchClause *wildcard_clause = nullptr;
};

struct CheckedEffectDispatch {
    std::shared_ptr<FuncDecl> adapter;
    const FuncDecl *function = nullptr;
    std::optional<std::size_t> function_instance;
    std::size_t file = 0;
    TypeId result = 0;
    std::vector<GenericArgument> arguments;
    std::vector<GenericArgument> call_arguments;
    std::vector<GenericArgument> operation_arguments;
    std::size_t operation_parameter_count = 0;
    CheckedExpressions body;
    ConstraintSet constraints;
    std::vector<GenericParameter> generic_parameters;
};

struct CheckedFunctionInstance {
    const FuncDecl *function = nullptr;
    std::size_t file = 0;
    std::size_t arity = 0;
    GenericBindings bindings;
    std::vector<GenericArgument> specialization_arguments;
    EffectOperationUses operation_uses;
    std::vector<GenericParameter> parameters;
    CheckedExpressions body;
    ConstraintSet constraints;
};

[[nodiscard]] HIRProgram make_hir_program(HIRTypeTable types, const std::vector<SourceFile> &files,
    const CheckedExpressions &facts, const SourceBindings &symbols,
    const std::vector<CheckedEffectDispatch> &dispatches,
    const std::vector<CheckedCatchDispatch> &catch_dispatches,
    const std::vector<CheckedFunctionInstance> &instances,
    const std::unordered_map<const FuncDecl *, ConstraintSet> &constraints, bool test_mode = false);

[[nodiscard]] MirVerificationResult verify_one_shot_continuations(const MirProgram &program);

class MirVerifier {
public:
    [[nodiscard]] static MirVerificationResult verify(const MirProgram &program);
};

[[nodiscard]] MirVerificationResult verify_mir_analysis(
    const MirProgram &program, bool concrete, bool continuations_prepared = false);

class MirBuilder {
public:
    [[nodiscard]] static MirProgram lower(const VerifiedHIR &verified);
};

struct HIRVerificationResult {
    std::vector<DiagnosticRecord> diagnostics;
    std::unique_ptr<VerifiedHIR> verified;
    [[nodiscard]] bool valid() const { return diagnostics.empty() && verified != nullptr; }
};

[[nodiscard]] HIRVerificationResult verify_hir(const HIRProgram &program);

} // namespace ryo::compiler
