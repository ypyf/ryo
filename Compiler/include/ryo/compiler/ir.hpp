#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <ryo/compiler/big_int.hpp>
#include <ryo/compiler/hir_types.hpp>
#include <ryo/compiler/parser.hpp>
#include <ryo/compiler/scalar_operator.hpp>
#include <ryo/compiler/source_bindings.hpp>
#include <ryo/compiler/type_layout.hpp>

namespace ryo::compiler {

using NodeId = std::uint32_t;
using FunctionId = std::uint32_t;
using SlotId = std::uint32_t;
using ScopeId = std::uint32_t;

using ValueId = std::uint32_t;
using BlockId = std::uint32_t;
using EdgeId = std::uint32_t;

enum class HIRValueCategory {
    Value,
    Location,
    Never,
};

struct HIRLocationRoot {
    enum class Kind { Local, Parameter, Receiver, Temporary, Indirect } kind = Kind::Local;
    std::optional<DeclarationId> declaration;
    std::optional<NodeId> initializer;
    std::optional<NodeId> pointer_value;
};

struct HIRLocationProjection {
    enum class Kind { Field, EnumPayload, Index } kind = Kind::Field;
    DeclarationId declaration = 0;
    std::optional<NodeId> index;
};

struct HIRLocationPath {
    HIRLocationRoot root;
    std::vector<HIRLocationProjection> projections;
    TypeId root_type = 0;
    TypeId result_type = 0;
};

struct HIRArgument {
    NodeId value = 0;
    TypeId parameter_type = 0;
};

struct HIRCallTarget {
    enum class Kind { Function, Method } kind = Kind::Function;
    FunctionId function = 0;
    std::vector<GenericArgument> arguments;
};

enum class HIRExpressionKind {
    Constant,
    Integer,
    String,
    Boolean,
    Null,
    Unit,
    Read,
    ConstructStruct,
    ConstructArray,
    ConstructEnum,
    Call,
    Perform,
    Handle,
    Resume,
    Convert,
    ArrayToSlice,
    AddressOf,
    Dereference,
    Index,
    SliceConstruct,
    TypeSize,
    TypeAlignment,
    Unary,
    Binary,
    Panic,
    Print,
};

enum class HIRStatementKind {
    Local,
    Assignment,
    Expression,
    If,
    While,
    Switch,
    Break,
    Continue,
    Return,
};

enum class HIRIntrinsic {
    Panic,
    Print,
};

enum class HIRDeclarationKind {
    Type,
    Function,
    Value,
    Field,
    Variant,
    Parameter,
    Local,
};

struct HIRDeclaration {
    DeclarationId id = 0;
    HIRDeclarationKind kind = HIRDeclarationKind::Local;
    std::string name;
    std::size_t file_index = 0;
    std::optional<DeclarationId> parent;
    TypeId type = 0;
    SourceSpan span;
};

struct HIRParameter {
    DeclarationId declaration = 0;
    std::string name;
    TypeId type = 0;
    SourceSpan span;
};

struct HIRTypeConstraint {
    enum class Kind { Equal, Convertible, Integer, Pointer, EqualityComparable } kind = Kind::Equal;
    TypeId left = 0;
    std::optional<TypeId> right;
    SourceSpan span;
};

struct HIRConstantConstraint {
    enum class Kind { Equal, Representable, Boolean, Defined } kind = Kind::Defined;
    ConstantExpression left;
    std::optional<ConstantExpression> right;
    std::optional<TypeId> type;
    SourceSpan span;
    [[nodiscard]] std::optional<bool> satisfied(const HIRTypeTable &types) const;
};

struct HandlerBinding {
    struct Operation {
        std::string name;
        FunctionId function = 0;
    };
    TypeId effect_type = 0;
    std::size_t entry = 0;
    std::vector<Operation> operations;
};

struct ResolvedHandlerSelection {
    struct Operation {
        std::string name;
        const FuncDecl *handler = nullptr;
    };
    TypeId effect = 0;
    std::size_t entry = 0;
    std::vector<Operation> operations;
};

struct HIRExpression {
    NodeId id = 0;
    SourceSpan span;
    HIRExpressionKind kind = HIRExpressionKind::Read;
    TypeId type = 0;
    HIRValueCategory category = HIRValueCategory::Value;
    ScalarOperator scalar_operator = ScalarOperator::None;
    std::string literal;
    std::optional<BigInt> integer_value;
    std::optional<ConstantExpression> constant;
    std::string operation;
    std::optional<DeclarationId> declaration;
    std::optional<HIRCallTarget> resolved_call;
    std::optional<HIRIntrinsic> intrinsic;
    std::optional<NodeId> receiver;
    std::optional<NodeId> operand;
    std::optional<NodeId> index;
    std::optional<NodeId> left;
    std::optional<NodeId> right;
    std::vector<HIRArgument> arguments;
    std::vector<NodeId> handler_entries;
    std::vector<HandlerBinding> handler_bindings;
    std::vector<NodeId> body;
    std::optional<std::string> effect_operation;
    std::optional<TypeId> effect_type;
    std::optional<TypeId> continuation_result_type;
    std::vector<std::pair<DeclarationId, NodeId>> field_values;
    std::optional<DeclarationId> variant;
    std::optional<TypeId> layout_type;
    std::optional<HIRLocationPath> location;
};

struct HIRSwitchCase {
    DeclarationId variant = 0;
    std::optional<HIRParameter> binding;
    bool discard_payload = false;
    std::vector<NodeId> body;
};

struct HIRStatement {
    NodeId id = 0;
    SourceSpan span;
    HIRStatementKind kind = HIRStatementKind::Expression;
    bool is_if_case = false;
    std::string name;
    std::optional<NodeId> expression;
    std::optional<NodeId> second_expression;
    std::optional<HIRParameter> binding;
    std::vector<NodeId> body;
    std::vector<NodeId> else_body;
    std::vector<HIRSwitchCase> cases;
};

struct HIRFunction {
    FunctionId id = 0;
    DeclarationId declaration = 0;
    std::size_t file_index = 0;
    std::string name;
    std::vector<GenericParameter> generic_parameters;
    std::vector<HIRTypeConstraint> type_constraints;
    std::vector<HIRConstantConstraint> constant_constraints;
    std::optional<HIRParameter> receiver;
    std::vector<HIRParameter> parameters;
    TypeId return_type = 0;
    std::vector<TypeId> effect_bounds;
    std::vector<NodeId> body;
    bool is_private = false;
    bool is_handler = false;
    bool is_entry = false;
    bool is_test_entry = false;
    bool is_test_failure_handler = false;
    std::string test_name;
    std::optional<std::string> external_symbol;
    SourceSpan span;
};

struct HIRProgram {
    HIRTypeTable types;
    std::vector<HIRDeclaration> declarations;
    std::vector<HIRFunction> functions;
    std::vector<HIRExpression> expressions;
    std::vector<HIRStatement> statements;
    bool test_mode = false;
};

enum class MirDeclarationKind {
    Type,
    Function,
    Field,
    Variant,
    Parameter,
    Local,
};

struct MirDeclaration {
    DeclarationId id = 0;
    MirDeclarationKind kind = MirDeclarationKind::Local;
    std::string name;
    std::size_t file_index = 0;
    std::optional<DeclarationId> parent;
    TypeId type = 0;
    SourceSpan span;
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
};

struct LocationProjection {
    enum class Kind {
        Field,
        EnumPayload,
        Index,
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
    std::vector<LocationProjection> projections;
    std::uint32_t scope_depth = 0;
    ScopeId scope = 0;
    bool fresh_on_initialize = false;
    std::optional<ValueId> pointer_value;
    SourceSpan span;
};

enum class MirOpcode {
    Constant,
    Read,
    Initialize,
    Assign,
    AddressOf,
    TypeSize,
    TypeAlignment,
    ConstructStruct,
    ConstructArray,
    ConstructEnum,
    Call,
    Perform,
    HandleBegin,
    HandleEnd,
    Resume,
    Print,
    Unary,
    Binary,
    Convert,
    ArrayToSlice,
    SliceConstruct,
};

struct MirInstruction {
    NodeId id = 0;
    ScopeId scope = 0;
    MirOpcode opcode = MirOpcode::Constant;
    ScalarOperator scalar_operator = ScalarOperator::None;
    std::optional<ValueId> result;
    std::optional<SlotId> destination;
    TypeId type = 0;
    std::vector<ValueId> operands;
    std::vector<SlotId> slots;
    std::vector<DeclarationId> members;
    std::optional<FunctionId> callee;
    std::vector<GenericArgument> generic_arguments;
    // Type operands are used by type-level intrinsics such as sizeof/alignof.
    std::vector<TypeId> type_operands;
    std::optional<std::string> effect_operation;
    std::optional<TypeId> effect_type;
    std::optional<FunctionId> static_handler;
    std::optional<TypeId> continuation_result_type;
    std::optional<NodeId> handler_scope;
    std::vector<HandlerBinding> handler_bindings;
    std::optional<NodeId> variant;
    std::optional<TypeId> print_type;
    bool integer_literal = false;
    std::optional<BigInt> integer_value;
    std::optional<ConstantExpression> constant;
    std::string text;
    std::string source_location;
    SourceSpan span;
};

enum class MirTerminatorKind {
    Branch,
    ConditionalBranch,
    Switch,
    Panic,
    Return,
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
    EdgeId id = 0;
    BlockId target = 0;
    MirEdgeKind kind = MirEdgeKind::Normal;
    std::optional<DeclarationId> variant;
    std::vector<ValueId> arguments;
    SourceSpan span;
};

struct MirTerminator {
    MirTerminatorKind kind = MirTerminatorKind::Unreachable;
    std::vector<ValueId> operands;
    std::vector<MirEdge> successors;
    SourceSpan span;
};

struct MirBlock {
    BlockId id = 0;
    std::uint32_t scope_depth = 0;
    bool effect_completion_entry = false;
    SourceSpan span;
    struct Parameter {
        ValueId value = 0;
        TypeId type = 0;
    };
    std::vector<Parameter> parameters;
    std::vector<MirInstruction> instructions;
    std::optional<MirTerminator> terminator;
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

struct MirFunction {
    FunctionId id = 0;
    DeclarationId declaration = 0;
    std::string name;
    bool has_receiver = false;
    bool is_handler = false;
    bool is_entry = false;
    bool is_test_entry = false;
    bool is_test_failure_handler = false;
    std::string test_name;
    std::optional<std::string> external_symbol;
    bool has_continuation = false;
    std::vector<GenericParameter> generic_parameters;
    std::vector<HIRTypeConstraint> type_constraints;
    std::vector<HIRConstantConstraint> constant_constraints;
    std::size_t file_index = 0;
    TypeId return_type = 0;
    std::vector<TypeId> effect_bounds;
    std::vector<SlotId> parameter_slots;
    std::vector<MirScope> scopes;
    std::vector<MirSlot> slots;
    std::vector<MirBlock> blocks;
    std::vector<MirPointerFact> pointer_facts;
    std::vector<MirContinuationPoint> continuation_points;
};

struct MirProgram {
    HIRTypeTable types;
    std::vector<MirDeclaration> declarations;
    std::vector<MirFunction> functions;
    bool test_mode = false;
};

struct MirDiagnostic {
    FunctionId function = 0;
    std::optional<BlockId> block;
    SourceSpan span;
    std::string message;
};

[[nodiscard]] std::vector<MirDiagnostic> collect_monomorphized_mir(MirProgram &program);

// Computes the stack-bounded values that must survive each potentially
// suspending effect operation or effectful call.
void analyze_mir_continuations(MirProgram &program);

enum class MirDumpStage {
    Initial,
    Verified,
};


struct MirVerificationResult {
    std::vector<MirDiagnostic> diagnostics;

    [[nodiscard]] bool valid() const { return diagnostics.empty(); }
};

struct ResolvedExpression {
    const Expr *applied_reference = nullptr;
    std::optional<ConstantExpression> constant;
    bool evaluate_constant_base = false;
    enum class MethodBase {
        None,
        Value,
        Address,
    } method_base = MethodBase::None;
    const FuncDecl *function = nullptr;
    const VariantDecl *variant = nullptr;
    const TypeDecl *type = nullptr;
    std::vector<const FieldDecl *> fields;
};

[[nodiscard]] HIRProgram make_hir_program(HIRTypeTable types, const std::vector<SourceFile> &files,
    const std::unordered_map<const Expr *, TypeId> &expression_types,
    const std::unordered_map<const Expr *, BigInt> &integer_constants,
    const std::unordered_map<const Expr *, bool> &boolean_constants,
    const std::unordered_map<const Expr *, HIRValueCategory> &expression_categories,
    const std::unordered_map<const Expr *, std::vector<GenericArgument>>
        &expression_generic_arguments,
    const std::unordered_map<const Expr *, TypeId> &implicit_conversions,
    const std::unordered_map<const Expr *, TypeId> &implicit_conversion_sources,
    const std::unordered_map<const Expr *, ResolvedExpression> &resolved_expressions,
    const std::unordered_map<const EnumPattern *, const VariantDecl *> &resolved_patterns,
    const std::unordered_map<const EnumPattern *, TypeId> &resolved_pattern_payloads,
    const SourceBindings &symbols,
    const std::unordered_map<const TypeExpr *, TypeId> &checked_type_expressions,
    const std::unordered_map<const Expr *, TypeId> &effect_calls,
    const std::unordered_map<const Expr *, std::vector<ResolvedHandlerSelection>>
        &handler_selections,
    const std::unordered_map<const FuncDecl *, TypeId> &handler_result_types,
    const std::unordered_map<const FuncDecl *, std::vector<HIRTypeConstraint>> &type_constraints,
    const std::unordered_map<const FuncDecl *, std::vector<HIRConstantConstraint>>
        &constant_constraints,
    bool test_mode = false);

class MirVerifier {
public:
    [[nodiscard]] MirVerificationResult verify(const MirProgram &program) const;
};

[[nodiscard]] MirVerificationResult verify_mir_analysis(
    const MirProgram &program, bool concrete, bool continuations_prepared = false);

class MirBuilder {
public:
    [[nodiscard]] MirProgram lower(const VerifiedHIR &verified) const;
};

struct HIRVerificationResult {
    std::vector<std::string> diagnostics;
    std::unique_ptr<VerifiedHIR> verified;
    [[nodiscard]] bool valid() const { return diagnostics.empty() && verified != nullptr; }
};

[[nodiscard]] HIRVerificationResult verify_hir(const HIRProgram &program);

} // namespace ryo::compiler
