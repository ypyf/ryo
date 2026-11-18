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
    Copy,
    Owned,
    SharedBorrow,
    MutableBorrow,
    Location,
    Never,
};

enum class HIRTransferMode {
    Copy,
    Move,
    SharedBorrow,
    MutableBorrow,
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
        EnumPayload } kind = Kind::Field;
    DeclarationId declaration = 0;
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
    HIRTransferMode transfer = HIRTransferMode::Copy;
};

struct HIRCallTarget {
    enum class Kind { Function,
        Method } kind = Kind::Function;
    FunctionId function = 0;
    HIRTransferMode receiver_mode = HIRTransferMode::Copy;
    std::vector<TypeId> type_arguments;
};

enum class HIRExpressionKind {
    Integer,
    String,
    Boolean,
    Unit,
    Read,
    ConstructStruct,
    ConstructEnum,
    Allocate,
    Call,
    Convert,
    BorrowShared,
    BorrowMutable,
    AddressOf,
    Dereference,
    Unary,
    Binary,
    Panic,
    Drop,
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
    New,
    Drop,
    Addr,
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
    bool is_private = false;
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
    bool has_copy_marker = false;
    std::optional<TypeLayoutFacts> layout;
    std::vector<HIRField> fields;
    std::vector<HIRVariant> variants;
    std::vector<HIRInterfaceMethod> interface_methods;
    std::vector<TypeId> embedded_interfaces;
    std::optional<TypeId> underlying;
    std::optional<FunctionId> drop_function;
    TypeDecl::Kind declaration_kind = TypeDecl::Kind::Struct;
    SourceSpan span;
};

struct HIRParameter {
    DeclarationId declaration = 0;
    std::string name;
    TypeId type = 0;
    SourceSpan span;
};

struct HIRExpression {
    NodeId id = 0;
    SourceSpan span;
    HIRExpressionKind kind = HIRExpressionKind::Read;
    TypeId type = 0;
    HIRValueCategory category = HIRValueCategory::Copy;
    std::string literal;
    std::string operation;
    std::optional<DeclarationId> declaration;
    std::optional<HIRCallTarget> resolved_call;
    std::optional<HIRIntrinsic> intrinsic;
    std::optional<NodeId> receiver;
    std::optional<NodeId> operand;
    std::optional<NodeId> left;
    std::optional<NodeId> right;
    std::vector<HIRArgument> arguments;
    std::vector<std::pair<DeclarationId, NodeId>> field_values;
    std::optional<DeclarationId> variant;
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
    HIRTransferMode initializer_transfer = HIRTransferMode::Copy;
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
    std::vector<NodeId> body;
    bool is_private = false;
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
    bool is_private = false;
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
    bool has_copy_marker = false;
    std::optional<TypeLayoutFacts> layout;
    std::vector<MirField> fields;
    std::vector<MirVariant> variants;
    std::vector<MirInterfaceMethod> interface_methods;
    std::vector<TypeId> embedded_interfaces;
    std::optional<TypeId> underlying;
    std::optional<FunctionId> drop_function;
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

enum class MirStorageKind {
    Unknown,
    Stack,
    Heap,
};

struct LocationProjection {
    enum class Kind {
        Field,
        EnumPayload,
        Dereference,
    } kind = Kind::Field;
    NodeId declaration = 0;
    bool operator==(const LocationProjection &) const = default;
};

struct MirDependencySource {
    std::size_t parameter = 0;
    std::vector<LocationProjection> projections;
    std::vector<EdgeId> guard_edges;
    bool operator==(const MirDependencySource &) const = default;
};

struct MirDependencySummaryEntry {
    std::vector<LocationProjection> result_projections;
    std::vector<MirDependencySource> sources;
    bool operator==(const MirDependencySummaryEntry &) const = default;
};

enum class MirPropertyKnowledge {
    KnownCopy,
    KnownNonCopy,
    KnownBorrow,
    KnownNoBorrow,
    KnownDrop,
    KnownNoDrop,
    RequiresConstraint,
    Unknown,
};

struct MirSymbolicTypeProperties {
    MirPropertyKnowledge copy = MirPropertyKnowledge::Unknown;
    MirPropertyKnowledge borrow = MirPropertyKnowledge::Unknown;
    MirPropertyKnowledge drop = MirPropertyKnowledge::Unknown;
    std::optional<TypeExpr> predicate;
};

struct MirSlot {
    SlotId id = 0;
    LocationRootKind root_kind = LocationRootKind::Local;
    NodeId root_declaration = 0;
    TypeId type = 0;
    std::vector<LocationProjection> projections;
    std::uint32_t scope_depth = 0;
    std::optional<ValueId> raw_pointer_value;
    SourceSpan span;
    MirStorageKind storage = MirStorageKind::Unknown;
};

enum class MirOpcode {
    Constant,
    Copy,
    Read,
    Move,
    Initialize,
    Assign,
    ReadField,
    WriteField,
    BorrowShared,
    BorrowMutable,
    ReborrowShared,
    ReborrowMutable,
    AddressOf,
    RawRead,
    RawWrite,
    ConstructStruct,
    ConstructEnum,
    Allocate,
    TestEnumTag,
    Call,
    Print,
    Unary,
    Binary,
    Convert,
    Drop,
    Release,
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
    std::optional<NodeId> variant;
    std::optional<TypeId> print_type;
    bool drop_before_write = false;
    std::uint32_t effects = 0;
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

enum class OwnerState {
    Uninit,
    Live,
    Moved,
    Dropped,
};

struct MirOwnerStateFact {
    BlockId block = 0;
    SlotId slot = 0;
    OwnerState state = OwnerState::Uninit;
};

struct MirEdge {
    EdgeId id = 0;
    BlockId target = 0;
    MirEdgeKind kind = MirEdgeKind::Normal;
    std::optional<DeclarationId> variant;
    std::optional<std::uint32_t> cleanup_block;
    std::vector<ValueId> arguments;
    SourceSpan span;
    std::vector<MirOwnerStateFact> owner_states;
};

struct MirTerminator {
    MirTerminatorKind kind = MirTerminatorKind::Unreachable;
    std::vector<ValueId> operands;
    std::vector<MirEdge> successors;
    std::optional<std::uint32_t> cleanup_block;
    SourceSpan span;
};

struct MirBlock {
    BlockId id = 0;
    std::uint32_t scope_depth = 0;
    SourceSpan span;
    std::vector<MirOwnerStateFact> owner_states;
    std::vector<MirOwnerStateFact> owner_exit_states;
    struct Parameter {
        ValueId value = 0;
        TypeId type = 0;
    };
    std::vector<Parameter> parameters;
    std::vector<MirInstruction> instructions;
    std::optional<MirTerminator> terminator;
};

struct MirCleanupAction {
    enum class Kind {
        InvokeUserDrop,
        DestroyOwnedFields,
        ReleaseStorage,
        EndTemporary,
    } kind = Kind::InvokeUserDrop;
    SlotId slot = 0;
    std::optional<FunctionId> callee;
    SourceSpan span;
};

struct MirCleanupBlock {
    std::uint32_t id = 0;
    EdgeId source_edge = 0;
    std::vector<MirCleanupAction> actions;
    std::optional<BlockId> continuation;
    MirEdgeKind terminal_kind = MirEdgeKind::Normal;
    std::uint32_t effects = 0;
};

struct MirLoanFact {
    ValueId value = 0;
    SlotId source = 0;
    std::vector<LocationProjection> source_projections;
    bool mutable_ = false;
    std::vector<SlotId> dependencies;
    std::optional<std::pair<BlockId, std::size_t>> definition;
    std::optional<std::pair<BlockId, std::size_t>> last_use;
    std::vector<ValueId> loan_set;
};

struct MirRawPointerFact {
    ValueId value = 0;
    std::optional<SlotId> target;
    bool proven = false;
    std::string message;
    SourceSpan span;
};

struct MirFunction {
    FunctionId id = 0;
    DeclarationId declaration = 0;
    std::string name;
    std::vector<std::string> type_parameters;
    std::vector<std::optional<TypeExpr>> type_parameter_constraints;
    std::size_t file_index = 0;
    TypeId return_type = 0;
    std::vector<SlotId> parameter_slots;
    std::vector<MirSlot> slots;
    std::vector<MirBlock> blocks;
    std::vector<MirLoanFact> loans;
    std::vector<MirRawPointerFact> raw_pointer_facts;
    std::vector<MirSymbolicTypeProperties> symbolic_type_properties;
    std::vector<MirDependencySummaryEntry> dependency_summary;
    std::vector<MirCleanupBlock> cleanup_blocks;
    std::uint32_t effects = 0;
};

struct MirProgram {
    std::vector<MirType> types;
    std::vector<MirDeclaration> declarations;
    std::vector<MirFunction> functions;
};

[[nodiscard]] std::vector<std::string> collect_monomorphized_mir(MirProgram &program);

enum class MirDumpStage {
    Initial,
    Owner,
    Borrow,
    Drop,
    Cleanup,
    Verified,
};

struct MirDiagnostic {
    FunctionId function = 0;
    std::optional<BlockId> block;
    SourceSpan span;
    std::string message;
};

enum class Effect : std::uint32_t {
    Alloc = 1U << 0U,
    MoveOwned = 1U << 1U,
    DropOwned = 1U << 2U,
    UnsafeDeref = 1U << 3U,
    Block = 1U << 4U,
    Spawn = 1U << 5U,
    Fatal = 1U << 6U,
};

struct EffectFact {
    FunctionId function = 0;
    std::uint32_t effects = 0;
};

struct EffectDiagnostic {
    FunctionId function = 0;
    SourceSpan span;
    std::string message;
};

struct EffectAnalysisResult {
    std::vector<EffectFact> summaries;
    std::vector<EffectDiagnostic> diagnostics;
    [[nodiscard]] bool valid() const { return diagnostics.empty(); }
};

struct MirVerificationResult {
    std::vector<MirDiagnostic> diagnostics;

    [[nodiscard]] bool valid() const
    {
        return diagnostics.empty();
    }
};

[[nodiscard]] HIRProgram make_hir_program(const std::vector<SourceFile> &files,
    const std::unordered_map<const Expr *, TypeExpr> &expression_types,
    const std::unordered_map<const Expr *, HIRValueCategory> &expression_categories,
    const std::unordered_map<const Expr *, std::vector<TypeExpr>> &expression_type_arguments,
    const std::unordered_map<const TypeExpr *, const TypeDecl *> &resolved_type_references);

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

class DropEffectAnalyzer {
public:
    [[nodiscard]] EffectAnalysisResult analyze(MirProgram &program) const;
};

[[nodiscard]] TypeId intern_type(HIRProgram &program, const TypeExpr &type);

} // namespace ryo::compiler
