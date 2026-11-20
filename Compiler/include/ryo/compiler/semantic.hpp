#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <ryo/compiler/ir.hpp>
#include <ryo/compiler/parser.hpp>

namespace ryo::compiler {

struct SemanticDiagnostic {
    std::size_t file_index = 0;
    SourceSpan span;
    std::string message;
};

struct SemanticResult {
    std::vector<SemanticDiagnostic> diagnostics;
    HIRProgram hir_program;
};

class SemanticAnalyzer {
public:
    explicit SemanticAnalyzer(const std::vector<SourceFile> &files);
    [[nodiscard]] SemanticResult analyze();

private:
    struct EnumPatternInfo {
        const VariantDecl *variant = nullptr;
        std::optional<std::string> binding;
        bool discard = false;
        std::optional<TypeExpr> payload_type;
    };

    struct FunctionRef {
        const FuncDecl *declaration = nullptr;
        std::size_t file_index = 0;
    };

    struct TypeRef {
        const TypeDecl *declaration = nullptr;
        std::size_t file_index = 0;
    };

    struct VariantRef {
        const TypeDecl *enum_declaration = nullptr;
        const VariantDecl *variant = nullptr;
    };

    void report(std::size_t file_index, std::string message, SourceSpan span = {});
    void collect_declarations();
    static std::string receiver_base_name(const TypeExpr &type);
    void validate_declarations();
    void validate_type_cycles();
    void record_type_references();
    void record_type_reference(const TypeExpr &type,
        const std::vector<std::string> &parameters);
    void visit_type_declaration(const std::string &name,
        std::unordered_map<std::string, int> &colors,
        std::unordered_set<std::string> &reported);
    void validate_type_decl(const TypeDecl &type, std::size_t file_index);
    void validate_copy_marker(const TypeDecl &type, std::size_t file_index);
    void validate_func_decl(const FuncDecl &function, std::size_t file_index);
    void validate_type(const TypeExpr &type, std::size_t file_index,
        const std::vector<std::string> &parameters, bool constraint_position = false);
    [[nodiscard]] bool contains_borrow(const TypeExpr &type) const;
    [[nodiscard]] bool contains_borrow(const TypeExpr &type,
        std::unordered_set<std::string> &seen) const;
    [[nodiscard]] const TypeDecl &representation_decl(const TypeDecl &type) const;
    [[nodiscard]] TypeDecl::Kind representation_kind(const TypeDecl &type) const;
    [[nodiscard]] bool representation_has_field(const TypeDecl &type,
        std::string_view field_name) const;

    void validate_function_bodies();
    void check_function(const FuncDecl &function, std::size_t file_index);
    void check_block(const std::vector<StmtPtr> &statements, bool create_scope);
    void check_statement(const Stmt &statement);
    [[nodiscard]] bool block_can_fall_through(const std::vector<StmtPtr> &statements) const;
    [[nodiscard]] bool statement_can_fall_through(const Stmt &statement) const;
    void add_local(const std::string &name, const TypeExpr &type);
    void check_condition(const Expr &expression);
    void check_if_case(const Stmt &statement);
    [[nodiscard]] std::optional<EnumPatternInfo> check_enum_pattern(
        const EnumPattern &pattern, const TypeExpr &inspected, const TypeDecl &enum_type,
        std::string_view context);
    void check_return(const Stmt &statement);
    void check_switch(const Stmt &statement);

    std::optional<TypeExpr> infer_expression(const Expr &expression,
        const TypeExpr *expected = nullptr);
    std::optional<TypeExpr> infer_name(const std::string &name);
    [[nodiscard]] bool is_local_name(const std::string &name) const;
    [[nodiscard]] bool is_location(const Expr &expression) const;
    [[nodiscard]] bool is_conversion_name(const std::string &name) const;
    [[nodiscard]] const TypeDecl *declaration_for(const TypeExpr &type) const;
    [[nodiscard]] const TypeDecl *scalar_family(const TypeExpr &type) const;
    [[nodiscard]] bool is_scalar_value(const TypeExpr &type, const TypeDecl *kind) const;
    [[nodiscard]] bool is_copy_type(const TypeExpr &type,
        const std::vector<std::string> &copy_parameters = {}) const;
    [[nodiscard]] bool can_reborrow_shared(const TypeExpr &source,
        const TypeExpr &target, const Expr &expression) const;
    [[nodiscard]] HIRValueCategory classify_expression_category(const Expr &expression,
        const TypeExpr &type) const;
    [[nodiscard]] bool satisfies_interface(const TypeExpr &type, const TypeExpr &constraint,
        std::unordered_set<std::string> &active) const;
    [[nodiscard]] bool method_satisfies(const TypeExpr &type, const InterfaceMethod &method,
        const TypeExpr &interface_type,
        std::unordered_set<std::string> &active) const;
    [[nodiscard]] std::size_t type_decl_file(const TypeDecl &declaration) const;
    [[nodiscard]] bool variant_is_visible(const VariantDecl &variant,
        const TypeDecl &enum_declaration) const;
    std::optional<TypeExpr> infer_selector(const Expr &expression, const TypeExpr *expected);
    std::optional<TypeExpr> infer_struct_literal(const Expr &expression);
    std::optional<TypeExpr> infer_unary(const Expr &expression);
    std::optional<TypeExpr> infer_binary(const Expr &expression);
    std::optional<TypeExpr> infer_call(const Expr &expression, const TypeExpr *expected);
    std::optional<TypeExpr> infer_field(const Expr &expression);
    std::optional<TypeExpr> check_function_call(const FuncDecl &function,
        const std::vector<const Expr *> &arguments,
        const std::vector<TypeExpr> &type_arguments = {});
    bool check_argument_count(const std::vector<const Expr *> &arguments, std::size_t expected);
    std::optional<TypeExpr> check_method_call(const FuncDecl &function,
        const TypeExpr &receiver, const std::vector<const Expr *> &arguments);
    std::optional<TypeExpr> check_variant_call(const VariantRef &reference,
        const std::vector<TypeExpr> &type_arguments,
        const std::vector<const Expr *> &arguments, const TypeExpr *expected);
    static bool same_receiver(const TypeExpr &receiver, const TypeExpr &value);

    [[nodiscard]] const TypeDecl *find_structure(const TypeExpr &type) const;
    [[nodiscard]] const TypeDecl *find_enum(const TypeExpr &type) const;
    [[nodiscard]] const VariantDecl *find_variant(const TypeDecl &enum_type,
        std::string_view name) const;
    [[nodiscard]] TypeExpr named_type_with_arguments(const std::string &name,
        const std::vector<TypeExpr> &arguments) const;
    [[nodiscard]] TypeExpr substitute_payload(const TypeExpr &enum_type,
        const TypeExpr &payload) const;
    bool infer_type_arguments(const TypeExpr &pattern, const TypeExpr &actual,
        const std::vector<std::string> &parameters,
        std::vector<TypeExpr> &arguments) const;
    [[nodiscard]] TypeExpr substitute(const TypeExpr &type,
        const std::vector<std::string> &parameters,
        const std::vector<TypeExpr> &arguments) const;
    [[nodiscard]] TypeExpr resolve_alias(const TypeExpr &type) const;
    [[nodiscard]] bool same_type(const TypeExpr &left, const TypeExpr &right) const;
    [[nodiscard]] static std::string type_key(const TypeExpr &type);

    const std::vector<SourceFile> &files_;
    // Core declarations are compiler-owned and are available without a module
    // import. They participate in ordinary type lookup just like source
    // declarations, but are never emitted as user source declarations.
    std::vector<SemanticDiagnostic> diagnostics_;
    std::unordered_map<std::string, TypeRef> types_;
    std::unordered_map<std::string, FunctionRef> functions_;
    std::unordered_set<std::string> user_type_names_;
    std::unordered_set<std::string> user_function_names_;
    std::unordered_map<std::string, FunctionRef> methods_;
    std::unordered_set<const TypeDecl *> copy_markers_;
    const TypeDecl *copy_interface_ = nullptr;
    const TypeDecl *default_integer_type_ = nullptr;
    const TypeDecl *bool_type_ = nullptr;
    const TypeDecl *string_type_ = nullptr;
    std::unordered_set<const TypeDecl *> scalar_types_;
    std::unordered_map<std::string, std::size_t> type_parameter_counts_;
    std::size_t main_count_ = 0;
    std::size_t main_file_ = 0;
    std::size_t current_file_ = 0;
    const FuncDecl *current_function_ = nullptr;
    std::vector<std::unordered_map<std::string, TypeExpr>> scopes_;
    std::size_t loop_depth_ = 0;
    SourceSpan active_span_;
    std::unordered_map<const Expr *, TypeExpr> expression_types_;
    std::unordered_map<const Expr *, std::vector<TypeExpr>> expression_type_arguments_;
    std::unordered_set<const Expr *> enum_variant_expressions_;
    std::unordered_map<const TypeExpr *, const TypeDecl *> resolved_type_references_;
};

} // namespace ryo::compiler
