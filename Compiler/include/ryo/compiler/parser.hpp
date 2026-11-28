#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include <ryo/compiler/big_int.hpp>
#include <ryo/compiler/lexer.hpp>

namespace ryo::compiler {

struct SourceSpan {
    std::size_t file_index = 0;
    std::size_t begin_offset = 0;
    std::size_t end_offset = 0;
};

struct TypeDecl;
struct EffectDecl;
struct FuncDecl;
struct VariantDecl;
struct Stmt;

struct TestDecl {
    std::optional<std::string> name;
    std::vector<std::unique_ptr<Stmt>> body;
    SourceSpan span;
};

struct TypeExpr {
    enum class Kind {
        Named,
        Pointer,
        Slice,
        Unit,
    } kind = Kind::Named;
    std::string name;
    std::vector<TypeExpr> arguments;
    SourceSpan span;
};

struct Expr {
    enum class Kind {
        Integer,
        String,
        Boolean,
        Null,
        Unit,
        Name,
        Selector,
        Index,
        StructLiteral,
        Unary,
        Binary,
        Call,
        TypeConstructor,
        Handle,
        Resume,
    } kind = Kind::Name;
    std::string value;
    std::optional<BigInt> integer_value;
    std::vector<std::string> names;
    std::vector<TypeExpr> type_arguments;
    std::optional<TypeExpr> type_expression;
    std::vector<std::unique_ptr<Expr>> children;
    std::vector<std::unique_ptr<Stmt>> body;
    std::vector<std::unique_ptr<Expr>> handlers;
    SourceSpan span;
};

using StmtPtr = std::unique_ptr<Stmt>;
using ExprPtr = std::unique_ptr<Expr>;

struct EnumPattern {
    TypeExpr enum_type;
    std::string variant;
    std::optional<std::string> binding;
    bool discard = false;
    SourceSpan span;
    SourceSpan variant_span;
};

struct SwitchCase {
    EnumPattern pattern;
    std::vector<StmtPtr> body;
};

struct Stmt {
    enum class Kind {
        Local,
        Assignment,
        Expression,
        If,
        While,
        Switch,
        Break,
        Continue,
        Return,
    } kind = Kind::Expression;
    std::string name;
    std::optional<TypeExpr> declared_type;
    ExprPtr expression;
    std::optional<EnumPattern> pattern;
    ExprPtr second_expression;
    std::vector<StmtPtr> body;
    std::vector<StmtPtr> else_body;
    std::vector<SwitchCase> cases;
    SourceSpan span;
};

struct FieldDecl {
    bool is_private = false;
    std::string name;
    TypeExpr type;
    SourceSpan span;
};

struct InterfaceMethod {
    bool is_private = false;
    std::string name;
    std::vector<struct Parameter> parameters;
    std::optional<TypeExpr> return_type;
    SourceSpan span;
};

struct VariantDecl {
    std::string name;
    std::optional<TypeExpr> payload;
    SourceSpan span;
};

struct Parameter {
    std::string name;
    TypeExpr type;
    bool variadic = false;
    SourceSpan span;
};

struct TypeDecl {
    enum class Kind {
        Struct,
        Enum,
        Interface,
        Alias,
        NewType,
    } kind = Kind::Struct;
    bool is_private = false;
    std::string name;
    std::vector<std::string> parameters;
    std::vector<std::optional<TypeExpr>> parameter_constraints;
    std::vector<FieldDecl> fields;
    std::vector<VariantDecl> variants;
    std::vector<InterfaceMethod> interface_methods;
    std::vector<TypeExpr> embedded_interfaces;
    std::optional<TypeExpr> underlying;
    SourceSpan span;
};

struct FuncDecl {
    bool is_private = false;
    std::optional<TypeExpr> method_owner;
    std::optional<Parameter> receiver;
    std::string name;
    std::vector<std::string> type_parameters;
    std::vector<SourceSpan> type_parameter_spans;
    std::vector<std::optional<TypeExpr>> type_parameter_constraints;
    std::vector<Parameter> parameters;
    std::optional<TypeExpr> return_type;
    std::vector<StmtPtr> body;
    bool is_handler = false;
    bool is_test_entry = false;
    bool is_test_failure_handler = false;
    std::string test_name;
    std::optional<std::vector<TypeExpr>> uses;
    std::optional<std::string> external_symbol;
    SourceSpan span;
};

struct EffectDecl {
    bool is_private = false;
    std::string name;
    std::vector<std::string> parameters;
    std::vector<InterfaceMethod> operations;
    SourceSpan span;
};

struct ImportDecl {
    std::string path;
    std::optional<std::string> alias;
    SourceSpan span;
};

struct TopDecl {
    std::variant<TypeDecl, FuncDecl, EffectDecl> value;
};

struct SourceFile {
    std::size_t file_index = 0;
    std::string module_path;
    bool is_entry_module = true;
    std::vector<ImportDecl> imports;
    std::vector<TopDecl> declarations;
    std::vector<TestDecl> tests;
};

struct ParseDiagnostic {
    std::size_t line = 0;
    std::size_t column = 0;
    std::string message;
};

struct ParseResult {
    std::optional<SourceFile> source;
    std::vector<ParseDiagnostic> diagnostics;
};

[[nodiscard]] ParseResult parse(const std::vector<Token> &tokens);

} // namespace ryo::compiler
