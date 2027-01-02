#pragma once

#include <ryo/compiler/diagnostics.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

#include <ryo/compiler/big_float.hpp>
#include <ryo/compiler/big_int.hpp>
#include <ryo/compiler/lexer.hpp>
#include <ryo/compiler/source_location.hpp>

namespace ryo::compiler {

struct TypeDecl;
struct EffectDecl;
struct FuncDecl;
struct VariantDecl;
struct CatchClause;
struct Stmt;
struct Expr;
struct TypeExpr;

// The parser classifies token-local operator spelling. Type and value
// semantics are resolved by the type checker.
enum class SyntaxOperator {
    None,
    Negate,
    BitwiseNot,
    LogicalNot,
    AddressOf,
    Dereference,
    Add,
    Subtract,
    Multiply,
    Divide,
    Remainder,
    BitwiseAnd,
    BitwiseOr,
    BitwiseXor,
    ShiftLeft,
    ShiftRight,
    Equal,
    NotEqual,
    Less,
    LessEqual,
    Greater,
    GreaterEqual,
    TypeIs,
    LogicalAnd,
    LogicalOr,
    Assign,
    AddAssign,
    SubtractAssign,
    MultiplyAssign,
    DivideAssign,
    RemainderAssign,
    BitwiseAndAssign,
    BitwiseOrAssign,
    BitwiseXorAssign,
    ShiftLeftAssign,
    ShiftRightAssign,
};

struct GenericArgumentSyntax {
    std::shared_ptr<TypeExpr> type;
    std::shared_ptr<Expr> expression;
    SourceSpan span;
    bool expansion = false;
};

struct TestDecl {
    std::optional<std::string> name;
    std::vector<std::shared_ptr<Stmt>> body;
    SourceSpan span;
};

struct AttributeSyntax {
    std::string name;
    std::optional<std::string> argument;
    SourceSpan span;
};

enum class FunctionRole : std::uint8_t {
    Ordinary,
    Handler,
    Entry,
    Initializer,
    TestBody,
    TestEntry,
    EntryBody,
};

struct TestOrigin {
    std::string display_name;
};

struct TypeExpr {
    struct TupleRestPattern {
        std::optional<std::string> binding;
        SourceSpan span;
    };
    enum class Kind {
        Named,
        CFunction,
        Function,
        Pointer,
        Slice,
        Array,
        Tuple,
        TypeOf,
        Never,
    } kind = Kind::Named;
    std::optional<std::string> qualifier;
    std::string name;
    std::shared_ptr<TypeExpr> element;
    std::vector<GenericArgumentSyntax> generic_arguments;
    std::optional<TupleRestPattern> tuple_rest;
    SourceSpan span;
    std::shared_ptr<Expr> array_length;
    std::shared_ptr<Expr> queried_expression;
    std::shared_ptr<TypeExpr> queried_type;
    std::vector<TypeExpr> function_effects;
    bool omitted_array_length = false;
    bool read_only = false;
    bool c_variadic = false;
};

struct ConstraintExpr {
    std::vector<TypeExpr> terms;
    SourceSpan span;
    [[nodiscard]] bool inferred_length() const
    {
        return terms.size() == 1 && terms.front().omitted_array_length;
    }
};

struct FunctionLiteralParameter {
    std::string name;
    std::optional<TypeExpr> type;
    SourceSpan span;
};

struct Expr {
    enum class Kind {
        Integer,
        Floating,
        String,
        Boolean,
        Null,
        Name,
        Selector,
        Bracket,
        Slice, // children: base, start (zero if omitted), optional end.
        ArrayLiteral,
        TupleLiteral,
        StructLiteral,
        Unary,
        Binary,
        TypePredicate,
        Call,
        TypeConstructor,
        Handle,
        Catch,
        Resume,
        FunctionLiteral,
        Block,
    } kind = Kind::Name;
    std::string value; // String expressions contain decoded bytes; their span retains the spelling.
    std::optional<std::string> qualifier; // Qualified structure literal type.
    // Synthetic calls refer to a declaration in the same file by its syntax
    // index. This survives copying the file and appending more declarations.
    std::optional<std::size_t> generated_target;
    bool c_string = false;
    SyntaxOperator syntax_operator = SyntaxOperator::None;
    std::optional<BigInt> integer_value;
    std::optional<BigFloat> float_value;
    std::vector<std::string> names;
    std::vector<GenericArgumentSyntax> generic_arguments;
    std::vector<bool> call_argument_expansions;
    std::optional<TypeExpr> type_expression;
    std::optional<TypeExpr> type_pattern;
    std::vector<std::shared_ptr<Expr>> children;
    std::vector<std::shared_ptr<Stmt>> body;
    std::shared_ptr<Expr> function_expression_body;
    std::vector<FunctionLiteralParameter> function_parameters;
    std::optional<TypeExpr> function_return_type;
    std::optional<std::vector<TypeExpr>> function_uses;
    std::shared_ptr<Expr> handler;
    std::vector<std::shared_ptr<CatchClause>> catch_clauses;
    SourceSpan span;

    // A bracket application retains its base and written arguments. Whether
    // it denotes indexing or generic application is decided during checking.
    [[nodiscard]] const Expr &reference() const
    {
        return kind == Kind::Bracket ? *children.front() : *this;
    }
};

using StmtPtr = std::shared_ptr<Stmt>;
using ExprPtr = std::shared_ptr<Expr>;

struct CatchClause {
    ExprPtr operation;
    ExprPtr value;
    std::optional<std::vector<StmtPtr>> body;
    bool wildcard = false;
    SourceSpan span;
};

struct EnumPattern {
    std::optional<TypeExpr> enum_type;
    std::string variant;
    std::optional<std::string> binding;
    bool discard = false;
    SourceSpan span;
    SourceSpan variant_span;
};

struct SwitchCase {
    std::optional<EnumPattern> pattern;
    ExprPtr value;
    bool wildcard = false;
    std::vector<StmtPtr> body;
};

struct VarDecl {
    enum class Kind { Var, Let, Const } kind = Kind::Var;
    bool is_private = false;
    ExprPtr alignment = nullptr;
    std::string name;
    std::optional<ConstraintExpr> declared_type;
    ExprPtr expression;
    std::vector<std::string> generic_parameters;
    std::vector<bool> generic_parameter_packs;
    std::vector<SourceSpan> parameter_spans;
    std::vector<std::optional<ConstraintExpr>> parameter_constraints;
    std::optional<std::vector<StmtPtr>> body;
    SourceSpan span;
};

struct Stmt {
    enum class Kind {
        Declaration,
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
    } kind = Kind::Expression;
    std::optional<VarDecl> declaration;
    SyntaxOperator assignment_operator = SyntaxOperator::Assign;
    ExprPtr expression;
    std::optional<EnumPattern> pattern;
    ExprPtr second_expression;
    std::string expansion_item;
    std::optional<std::string> expansion_index;
    std::vector<StmtPtr> body;
    std::vector<StmtPtr> else_body;
    std::vector<SwitchCase> cases;
    SourceSpan span;
};

struct FieldDecl {
    bool is_private = false;
    std::string name;
    TypeExpr type;
    ExprPtr alignment = nullptr;
    SourceSpan span;
};

struct InterfaceMethod {
    std::vector<AttributeSyntax> attributes;
    bool is_private = false;
    bool is_suspending = false;
    std::string name;
    std::vector<std::string> generic_parameters;
    std::vector<bool> generic_parameter_packs;
    std::vector<SourceSpan> parameter_spans;
    std::vector<std::optional<ConstraintExpr>> parameter_constraints;
    std::vector<struct Parameter> parameters;
    std::optional<TypeExpr> return_type;
    std::optional<std::vector<TypeExpr>> uses;
    SourceSpan span;
};

struct VariantDecl {
    std::string name;
    std::optional<TypeExpr> payload;
    std::shared_ptr<Expr> value;
    SourceSpan span;
};

struct Parameter {
    std::string name;
    ConstraintExpr type;
    bool variadic = false;
    SourceSpan span;
    bool is_const = false;
};

struct TypeDecl {
    enum class Kind {
        Struct,
        Enum,
        Interface,
        Alias,
        NewType,
        Unknown,
    } kind = Kind::Struct;
    bool is_private = false;
    bool c_layout = false;
    ExprPtr alignment = nullptr;
    std::string name;
    std::vector<std::string> parameters = { };
    std::vector<std::optional<ConstraintExpr>> parameter_constraints = { };
    std::vector<FieldDecl> fields = { };
    std::vector<VariantDecl> variants = { };
    std::vector<InterfaceMethod> interface_methods = { };
    std::vector<TypeExpr> embedded_interfaces = { };
    std::optional<ConstraintExpr> underlying = std::nullopt;
    SourceSpan span = { };
};

struct InstanceSyntax {
    TypeExpr contract;
    TypeExpr target;
    std::vector<std::string> generic_parameters;
    std::vector<std::optional<ConstraintExpr>> parameter_constraints;
    std::vector<bool> generic_parameter_packs;
    SourceSpan span;
    // Members occupy a contiguous range in SourceFile::declarations.
    std::size_t first_member = 0;
    std::size_t member_count = 0;
};

struct FuncDecl {
    bool is_private = false;
    std::shared_ptr<TypeExpr> method_owner;
    std::shared_ptr<InstanceSyntax> instance;
    std::string name;
    std::vector<std::string> generic_parameters;
    std::vector<bool> generic_parameter_packs;
    std::vector<SourceSpan> parameter_spans;
    std::vector<std::optional<ConstraintExpr>> parameter_constraints;
    std::vector<Parameter> parameters;
    std::optional<TypeExpr> return_type;
    std::vector<StmtPtr> body;
    [[nodiscard]] const TypeExpr *owner_target() const
    {
        return instance ? &instance->target : method_owner.get();
    }

    bool is_control = false;
    std::vector<AttributeSyntax> attributes;
    FunctionRole role = FunctionRole::Ordinary;
    std::optional<TestOrigin> test_origin;
    std::optional<std::vector<TypeExpr>> uses;
    std::optional<std::string> external_symbol;
    std::optional<std::string> export_symbol;
    bool external_c_abi = false;
    bool c_variadic = false;
    SourceSpan span;
};

struct EffectDecl {
    bool is_private = false;
    bool is_error = false;
    std::string name;
    std::vector<std::string> parameters;
    std::vector<std::optional<ConstraintExpr>> parameter_constraints;
    std::vector<InterfaceMethod> operations;
    SourceSpan span;
};

struct ImportItem {
    std::vector<std::string> path;
    std::optional<std::string> alias;
    SourceSpan span;
};

struct ImportDecl {
    enum class Kind {
        Module,
        Symbols,
    } kind = Kind::Module;
    std::string path;
    std::optional<std::string> module_alias;
    std::vector<ImportItem> items;
    SourceSpan span;
};

struct TopDecl {
    std::variant<TypeDecl, FuncDecl, EffectDecl, VarDecl> value;
};

struct IfDecl {
    struct Branch {
        ExprPtr condition;
        std::vector<ImportDecl> imports;
        std::vector<TopDecl> declarations;
        std::vector<TestDecl> tests;
        std::vector<std::shared_ptr<InstanceSyntax>> instances;
        std::vector<IfDecl> conditional_declarations;
        std::vector<ExprPtr> compile_errors;
    };
    std::vector<Branch> branches;
    Branch fallback;
    SourceSpan span;
};

struct SourceFile {
    std::size_t file_index = 0;
    std::string module_path;
    bool is_root_module = true;
    bool is_virtual = false;
    std::vector<ImportDecl> imports;
    std::vector<TopDecl> declarations;
    std::vector<IfDecl> conditional_declarations;
    std::vector<TestDecl> tests;
    std::vector<std::shared_ptr<InstanceSyntax>> instances;
    std::vector<ExprPtr> compile_errors;

    [[nodiscard]] std::span<const TopDecl> members(const InstanceSyntax &instance) const
    {
        return std::span(declarations).subspan(instance.first_member, instance.member_count);
    }
};

struct ParseResult {
    std::optional<SourceFile> source;
    std::vector<DiagnosticRecord> diagnostics;
};

[[nodiscard]] ParseResult parse(const std::vector<Token> &tokens);

} // namespace ryo::compiler
