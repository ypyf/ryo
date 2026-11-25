#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <ryo/compiler/parser.hpp>
#include <ryo/compiler/type_layout.hpp>

namespace ryo::compiler {

using NodeId = std::uint32_t;
using TypeId = std::uint32_t;
using FunctionId = std::uint32_t;
using DeclarationId = std::uint32_t;
using SlotId = std::uint32_t;

using ValueId = std::uint32_t;
using BlockId = std::uint32_t;
using EdgeId = std::uint32_t;

enum class HIRValueCategory {
    Value,
    Location,
    Never,
};

struct HIRLocationRoot {
    enum class Kind { Local,
        Parameter,
        Receiver,
        Temporary,
        Indirect } kind = Kind::Local;
    std::optional<DeclarationId> declaration;
    std::optional<NodeId> initializer;
    std::optional<NodeId> pointer_value;
};

struct HIRLocationProjection {
    enum class Kind { Field,
        EnumPayload,
        Index } kind = Kind::Field;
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
    enum class Kind { Function,
        Method } kind = Kind::Function;
    FunctionId function = 0;
    std::vector<TypeId> type_arguments;
};

enum class HIRExpressionKind {
    Integer,
    String,
    Boolean,
    Null,
    Unit,
    Read,
    ConstructStruct,
    ConstructEnum,
    Call,
    Perform,
    Handle,
    Resume,
    Convert,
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

struct HIRField {
    DeclarationId declaration = 0;
    std::string name;
    TypeId type = 0;
    bool is_private = false;
    SourceSpan span;
};

struct HIRVariant {
    DeclarationId declaration = 0;
    std::string name;
    std::optional<TypeId> payload;
    SourceSpan span;
};

struct HIRInterfaceMethod {
    std::string name;
    std::vector<TypeId> parameter_types;
    std::vector<bool> variadic;
    std::optional<TypeId> return_type;
    SourceSpan span;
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

struct HIRType {
    TypeId id = 0;
    TypeExpr expression;
    DeclarationId declaration = 0;
    std::vector<std::string> parameters;
    std::vector<std::optional<TypeExpr>> parameter_constraints;
    std::optional<TypeLayoutFacts> layout;
    std::vector<HIRField> fields;
    std::vector<HIRVariant> variants;
    std::vector<HIRInterfaceMethod> interface_methods;
    std::vector<TypeId> embedded_interfaces;
    std::optional<TypeId> underlying;
    TypeDecl::Kind declaration_kind = TypeDecl::Kind::Struct;
    SourceSpan span;
};

struct HIRParameter {
    DeclarationId declaration = 0;
    std::string name;
    TypeId type = 0;
    SourceSpan span;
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
    TypeExpr effect;
    std::size_t entry = 0;
    std::vector<Operation> operations;
};

struct HIRExpression {
    NodeId id = 0;
    SourceSpan span;
    HIRExpressionKind kind = HIRExpressionKind::Read;
    TypeId type = 0;
    HIRValueCategory category = HIRValueCategory::Value;
    std::string literal;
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
    std::vector<std::string> type_parameters;
    std::vector<std::optional<TypeExpr>> type_parameter_constraints;
    std::optional<HIRParameter> receiver;
    std::vector<HIRParameter> parameters;
    TypeId return_type = 0;
    std::vector<TypeId> effect_bounds;
    std::vector<NodeId> body;
    bool is_private = false;
    bool is_handler = false;
    std::optional<std::string> external_symbol;
    SourceSpan span;
};

struct HIRProgram {
    std::vector<HIRType> types;
    std::vector<HIRDeclaration> declarations;
    std::vector<HIRFunction> functions;
    std::vector<HIRExpression> expressions;
    std::vector<HIRStatement> statements;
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

struct MirField {
    DeclarationId declaration = 0;
    std::string name;
    TypeId type = 0;
    bool is_private = false;
    SourceSpan span;
};

struct MirVariant {
    DeclarationId declaration = 0;
    std::string name;
    std::optional<TypeId> payload;
    SourceSpan span;
};

struct MirInterfaceMethod {
    std::string name;
    std::vector<TypeId> parameter_types;
    std::vector<bool> variadic;
    std::optional<TypeId> return_type;
    SourceSpan span;
};

struct MirType {
    TypeId id = 0;
    TypeExpr expression;
    DeclarationId declaration = 0;
    std::vector<std::string> parameters;
    std::vector<std::optional<TypeExpr>> parameter_constraints;
    std::optional<TypeLayoutFacts> layout;
    std::vector<MirField> fields;
    std::vector<MirVariant> variants;
    std::vector<MirInterfaceMethod> interface_methods;
    std::vector<TypeId> embedded_interfaces;
    std::optional<TypeId> underlying;
    TypeDecl::Kind declaration_kind = TypeDecl::Kind::Struct;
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
};

struct LocationProjection {
    enum class Kind {
        Field,
        EnumPayload,
        Index,
        Dereference,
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
    std::optional<ValueId> pointer_value;
    SourceSpan span;
};

enum class MirOpcode {
    Constant,
    Read,
    Initialize,
    Assign,
    ReadField,
    WriteField,
    AddressOf,
    PointerRead,
    PointerWrite,
    TypeSize,
    TypeAlignment,
    ConstructStruct,
    ConstructEnum,
    TestEnumTag,
    Call,
    Perform,
    HandleBegin,
    HandleEnd,
    Resume,
    Print,
    Unary,
    Binary,
    Convert,
    SliceConstruct,
};

struct MirInstruction {
    NodeId id = 0;
    MirOpcode opcode = MirOpcode::Constant;
    std::optional<ValueId> result;
    std::optional<SlotId> destination;
    TypeId type = 0;
    std::vector<ValueId> operands;
    std::vector<SlotId> slots;
    std::vector<DeclarationId> members;
    std::optional<FunctionId> callee;
    std::vector<TypeId> type_arguments;
    std::optional<std::string> effect_operation;
    std::optional<TypeId> effect_type;
    std::optional<FunctionId> static_handler;
    std::optional<TypeId> continuation_result_type;
    std::optional<NodeId> handler_scope;
    std::vector<HandlerBinding> handler_bindings;
    std::optional<NodeId> variant;
    std::optional<TypeId> print_type;
    std::string text;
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

struct MirFunction {
    FunctionId id = 0;
    DeclarationId declaration = 0;
    std::string name;
    bool has_receiver = false;
    bool is_handler = false;
    std::optional<std::string> external_symbol;
    bool has_continuation = false;
    std::vector<std::string> type_parameters;
    std::vector<std::optional<TypeExpr>> type_parameter_constraints;
    std::size_t file_index = 0;
    TypeId return_type = 0;
    std::vector<TypeId> effect_bounds;
    std::vector<SlotId> parameter_slots;
    std::vector<MirSlot> slots;
    std::vector<MirBlock> blocks;
    std::vector<MirPointerFact> pointer_facts;
    std::vector<MirContinuationPoint> continuation_points;
};

struct MirProgram {
    std::vector<MirType> types;
    std::vector<MirDeclaration> declarations;
    std::vector<MirFunction> functions;
};

[[nodiscard]] std::vector<std::string> collect_monomorphized_mir(MirProgram &program);

// Computes the stack-bounded values that must survive each potentially
// suspending effect operation or effectful call.
void analyze_mir_continuations(MirProgram &program);

enum class MirDumpStage {
    Initial,
    Verified,
};

struct MirDiagnostic {
    FunctionId function = 0;
    std::optional<BlockId> block;
    SourceSpan span;
    std::string message;
};

struct MirVerificationResult {
    std::vector<MirDiagnostic> diagnostics;

    [[nodiscard]] bool valid() const
    {
        return diagnostics.empty();
    }
};

struct ResolvedExpression {
    enum class MethodBase {
        None,
        Value,
        Address,
    } method_base = MethodBase::None;
    const FuncDecl *function = nullptr;
    const VariantDecl *variant = nullptr;
    const TypeDecl *type = nullptr;
};

[[nodiscard]] HIRProgram make_hir_program(const std::vector<SourceFile> &files,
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
        &handler_selections);

class MirVerifier {
public:
    [[nodiscard]] MirVerificationResult verify(const MirProgram &program) const;
};

[[nodiscard]] MirVerificationResult verify_mir_analysis(const MirProgram &program,
    bool concrete);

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

[[nodiscard]] TypeId intern_type(HIRProgram &program, const TypeExpr &type);

} // namespace ryo::compiler
