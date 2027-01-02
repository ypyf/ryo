#pragma once

#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include <ryo/compiler/diagnostics.hpp>
#include <ryo/compiler/ir.hpp>
#include <ryo/compiler/parser.hpp>

namespace ryo::compiler {

struct TypeCheckResult {
    std::vector<DiagnosticRecord> diagnostics;
    HIRProgram hir_program;
};

void resolve_object_lifetimes(HIRProgram &program);

// Final semantic check over resolved, typed expressions, before HIR verification.
[[nodiscard]] std::vector<DiagnosticRecord> check_object_lifetimes(
    const HIRProgram &program, bool closures_only = false);

struct CompileConditionResult {
    std::vector<std::optional<std::size_t>> selections;
    std::vector<DiagnosticRecord> diagnostics;
};

class TypeChecker {
public:
    explicit TypeChecker(const std::vector<SourceFile> &files, ModuleBindings imports = { },
        bool test_mode = false, bool c_long_32 = false, bool c_char_unsigned = false,
        ConstantEvaluationLimits constant_limits = { }, unsigned pointer_width = 64);
    [[nodiscard]] TypeCheckResult check(bool check_unsafe = false);
    // Module loading requests semantic decisions before loading selected imports.
    [[nodiscard]] CompileConditionResult select_compile_conditions(
        const std::vector<std::pair<std::size_t, const IfDecl *>> &conditions);

private:
    HIRTypeTable checked_types(SourceBindings &symbols);
    class ExpressionConstraints;
    using ModuleId = std::size_t;
    static constexpr ModuleId core_module = 0;
    static constexpr ModuleId invalid_module = static_cast<ModuleId>(-1);

    struct SymbolKey {
        ModuleId module = invalid_module;
        std::string name;

        friend bool operator==(const SymbolKey &, const SymbolKey &) = default;
    };

    struct SymbolKeyHash {
        std::size_t operator()(const SymbolKey &key) const noexcept
        {
            const auto module = std::hash<ModuleId> { }(key.module);
            const auto name = std::hash<std::string> { }(key.name);
            return module ^ (name + 0x9e3779b9U + (module << 6U) + (module >> 2U));
        }
    };
    void require_constant(Constraint constraint);
    void check_generic_argument(const GenericArgument &argument, GenericParameter::Kind kind,
        const std::optional<HIRType> &bound, SourceSpan span);
    void check_generic_arguments(const std::vector<SymbolId> &parameters,
        const std::vector<GenericArgument> &arguments, SourceSpan span);
    struct SemanticParameter {
        HIRType type;
        bool variadic = false;
        std::optional<std::vector<TypeId>> pack_types = std::nullopt;
    };
    struct CallArgumentComponent {
        const Expr *expression = nullptr;
        std::optional<std::size_t> tuple_index;
        std::optional<HIRType> type;
        const Parameter *pack_parameter = nullptr;
    };
    struct SemanticMethod {
        std::string name;
        std::vector<GenericParameter> generic_parameters;
        std::vector<SemanticParameter> parameters;
        std::optional<HIRType> return_type;
        std::vector<HIRType> uses_bounds;
        ConstraintSet constraints = { };
        bool is_private = false;
    };
    struct EffectRequirements {
        std::unordered_set<TypeId> uses;
        std::unordered_map<TypeId, SourceSpan> origins;

        // Diagnostic provenance does not affect effect-inference convergence.
        bool operator==(const EffectRequirements &other) const { return uses == other.uses; }
    };
    struct CheckedEffectBounds {
        std::vector<HIRType> uses;

        [[nodiscard]] bool empty() const { return uses.empty(); }
    };
    std::vector<SemanticParameter> parameter_types(const std::vector<Parameter> &parameters) const;
    HIRType parameter_value_type(const Parameter &parameter, const FuncDecl *function = nullptr);
    [[nodiscard]] bool is_type_pack_parameter(const Parameter &parameter) const;
    [[nodiscard]] std::optional<std::vector<GenericArgument>> normalize_fixed_generic_arguments(
        std::span<const SymbolId> parameters, const std::vector<GenericArgument> &arguments,
        std::size_t file_index, SourceSpan span, std::string_view arity_error);
    std::vector<GenericArgument> expand_generic_arguments(
        const std::vector<GenericArgumentSyntax> &syntax, std::size_t file,
        const std::unordered_map<std::string, SymbolId> &parameters);
    const Parameter *runtime_pack(const Expr &expression);
    std::optional<std::vector<GenericArgument>> generic_pack(const GenericArgumentSyntax &syntax,
        const std::unordered_map<std::string, SymbolId> &parameters) const;
    [[nodiscard]] std::optional<std::vector<GenericArgument>> normalize_function_generic_arguments(
        const FuncDecl &function, const std::vector<GenericArgument> &arguments, SourceSpan span);
    [[nodiscard]] std::optional<std::vector<GenericArgument>> normalize_generic_parameter_arguments(
        std::span<const SymbolId> parameters, const std::vector<GenericArgument> &arguments,
        std::size_t file, SourceSpan span, std::string_view arity_error);
    SemanticMethod method_type(const InterfaceMethod &method) const;
    [[nodiscard]] HIRType operation_result_type(const InterfaceMethod &operation) const;
    [[nodiscard]] HIRType function_result_type(const FuncDecl &function) const;
    [[nodiscard]] std::vector<std::string> function_type_parameter_names(
        const FuncDecl &function) const;
    [[nodiscard]] std::size_t function_parameter_offset(const FuncDecl &function) const;

    struct EnumPatternInfo {
        const VariantDecl *variant = nullptr;
        std::optional<std::string> binding;
        bool discard = false;
        std::optional<HIRType> payload_type;
    };

    struct FunctionRef {
        const FuncDecl *declaration = nullptr;
        std::size_t file_index = 0;
    };

    struct TypeRef {
        const TypeDecl *declaration = nullptr;
        std::size_t file_index = 0;
    };

    struct EffectRef {
        const EffectDecl *declaration = nullptr;
        std::size_t file_index = 0;
    };

    struct VarRef {
        const VarDecl *declaration = nullptr;
        std::size_t file_index = 0;
    };

    enum class SemanticState { Valid, Poisoned };

    struct LocalBinding {
        std::optional<TypeId> type;
        std::optional<ConstantExpression> constant = std::nullopt;
        bool read_only = false;
        const VarDecl *constant_declaration = nullptr;
        SemanticState state = SemanticState::Valid;
        const Parameter *pack = nullptr;
    };

    struct HandlerScope {
        bool closure = false;
        std::optional<TypeId> matched;
        const Expr *expression = nullptr;
        std::size_t file = 0;
        std::optional<HIRType> entry;
        SemanticState state = SemanticState::Valid;
        bool addressable = false;
        bool read_only = false;
        bool catches_errors = false;
        bool catch_all_errors = false;
        std::vector<TypeId> caught_errors;
        std::set<std::pair<TypeId, std::string>> caught_operations;
        std::vector<std::pair<const EffectDecl *, std::string>> deferred_catch_operations;
        std::vector<TypeId> encountered_errors;
        std::shared_ptr<CheckedCatchScope> checked_catch;
        std::shared_ptr<CheckedHandlerScope> checked;
        std::optional<HIRType> result;
        std::vector<GenericParameter> parameters;
        std::unordered_map<std::variant<const TypeExpr *, const ConstraintExpr *>, TypeId> types;
        EffectOperationUses operation_uses;
    };

    struct EffectImplementation {
        const InstanceSyntax *syntax = nullptr;
        const EffectDecl *effect = nullptr;
        std::size_t file = 0;
        TypeId effect_type = 0;
        TypeId target_type = 0;
        std::vector<GenericParameter> parameters;
        std::unordered_map<std::string, FunctionRef> members;
    };

    struct HandlerSelection {
        std::shared_ptr<HandlerScope> owner;
        HIRType effect;
        const EffectDecl *declaration = nullptr;
        std::size_t implementation = 0;
        std::vector<GenericArgument> arguments;
        std::vector<std::shared_ptr<HandlerScope>> environment;
        std::vector<std::pair<const CheckedHandlerScope *, TypeId>> masks;
    };

    struct VariantRef {
        const TypeDecl *enum_declaration = nullptr;
        const VariantDecl *variant = nullptr;
    };

    struct ImportedVariant {
        const TypeDecl *enum_declaration = nullptr;
        const VariantDecl *variant = nullptr;
    };

    struct ImportedEffectOperation {
        EffectRef effect;
        const InterfaceMethod *operation = nullptr;
    };

    struct ImportedSymbol {
        SymbolKey key;
        std::variant<TypeRef, EffectRef, FunctionRef, VarRef, ImportedVariant,
            ImportedEffectOperation>
            target;
    };

    using SymbolTarget = std::variant<std::nullptr_t, const TypeRef *, const EffectRef *,
        const FunctionRef *, const VarRef *>;

    struct ModuleMemberResolution {
        enum class State { NotModule, Missing, Private, Found };
        State state = State::NotModule;
        SymbolTarget target;

        template<typename T> [[nodiscard]] const T *get() const
        {
            const auto *value = std::get_if<const T *>(&target);
            return value ? *value : nullptr;
        }
    };

    struct SelectorResolution {
        ModuleMemberResolution module_member;
        const TypeRef *owner_type = nullptr;
        const EffectRef *owner_effect = nullptr;
        const TypeDecl *enum_type = nullptr;
        const VariantDecl *variant = nullptr;
        const InterfaceMethod *operation = nullptr;
        std::optional<TypeId> self_enum;
    };

    void report(std::size_t file_index, std::string message, SourceSpan span = { });
    void report(std::size_t file_index, DiagnosticCode code, SourceSpan span = { },
        DiagnosticArguments arguments = { });
    void report_type_mismatch(std::size_t file_index, std::string_view context,
        const HIRType &expected, const HIRType &actual, SourceSpan span = { });
    bool c_compatible(TypeId id, bool field = false) const;
    HIRType c_function_type(const FuncDecl &function);
    std::optional<HIRType> function_type(const FuncDecl &function);
    void check_c_vararg(const Expr &expression, const HIRType &actual);
    const FunctionRef *effect_member(std::string_view name) const;
    const FunctionRef *lookup_callee(const Expr &callee, std::size_t file) const;
    const FunctionRef *lookup_function(std::string_view name, std::size_t file) const;
    [[nodiscard]] SymbolKey symbol_key(std::string_view name, std::size_t file_index) const;
    [[nodiscard]] SymbolKey local_symbol_key(std::string_view name, std::size_t file_index) const;
    [[nodiscard]] static SymbolKey module_symbol_key(ModuleId module, std::string_view name);
    [[nodiscard]] ModuleId module_key(std::size_t file_index) const;
    [[nodiscard]] SymbolKey qualified_symbol(
        std::string_view qualifier, std::string_view name, std::size_t file_index) const;
    [[nodiscard]] SymbolTarget lookup_symbol(const SymbolKey &key) const;
    bool diagnose_test_only(
        const SymbolKey &key, std::size_t file, SourceSpan span, std::string_view owner = { });
    bool diagnose_test_method(const HIRType &receiver, const Expr &selector);
    void report_unresolved_name(const std::string &name, SourceSpan span);
    [[nodiscard]] ModuleMemberResolution resolve_module_member(
        const SymbolKey &key, std::size_t file) const;
    bool check_module_member(const ModuleMemberResolution &member, std::string_view qualifier,
        std::string_view name, std::size_t file, SourceSpan span);
    bool check_member_reference(const Expr &expression, std::size_t file);
    const VarRef *lookup_variable(const Expr &expression, std::size_t file) const;
    [[nodiscard]] SymbolKey syntax_symbol(const TypeExpr &syntax, std::size_t file) const;
    [[nodiscard]] std::optional<SymbolKey> expression_symbol(
        const Expr &expression, std::size_t file) const;
    using MemberKey = std::pair<SymbolId, std::string>;
    [[nodiscard]] MemberKey member_key(const HIRType &receiver, std::string_view name) const;
    void collect_methods();
    void validate_instance_headers();
    void validate_instance_coherence();
    void validate_instances();
    bool receiver_needs_address(const HIRType &parameter, const HIRType &argument, bool location);
    [[nodiscard]] bool can_take_address(const Expr &expression) const;
    void collect_effect_implementation(
        const InstanceSyntax &syntax, std::size_t file, TypeId effect_type, TypeId target_type);
    void validate_effect_implementations();
    std::optional<std::vector<GenericArgument>> match_effect_implementation(
        const EffectImplementation &implementation, TypeId effect, TypeId target);
    std::vector<SemanticMethod> interface_methods(
        const HIRType &interface, const HIRType &target) const;
    std::vector<HIRType> interface_prerequisites(
        const HIRType &interface, const HIRType &target) const;
    std::vector<TypeId> interface_bounds(
        const HIRType &subject, std::optional<std::vector<TypeId>> root = std::nullopt) const;
    void set_bounds(SymbolId symbol, const std::vector<TypeId> &terms);
    const ConstraintSet &bounds(SymbolId symbol) const;
    std::vector<TypeId> resolve_constraint(const ConstraintExpr &syntax, std::size_t file,
        const std::unordered_map<std::string, SymbolId> &parameters);
    std::vector<TypeId> checked_constraint(const ConstraintExpr &syntax) const;
    std::vector<TypeId> expand_constraint(const std::vector<TypeId> &bound) const;
    void validate_constraint(
        const ConstraintExpr &syntax, std::size_t file, const std::vector<std::string> &parameters);
    void check_bound(const GenericArgument &argument, const GenericParameter &parameter,
        TypeSubstitution &substitution, SourceSpan span);
    struct MethodSelection {
        FunctionRef function;
        std::vector<GenericArgument> arguments;
        SemanticMethod signature;
        std::optional<HIRInterfaceCall> interface_call;
    };
    struct MethodCandidateKey {
        TypeId target = 0;
        std::optional<TypeId> interface;
        ModuleId module = invalid_module;
        std::string name;

        friend bool operator==(const MethodCandidateKey &, const MethodCandidateKey &) = default;
    };
    struct MethodCandidateKeyHash {
        std::size_t operator()(const MethodCandidateKey &key) const noexcept
        {
            std::size_t result = std::hash<TypeId> { }(key.target);
            result ^= std::hash<ModuleId> { }(key.module) + 0x9e3779b9U + (result << 6U)
                + (result >> 2U);
            if (key.interface)
                result ^= std::hash<TypeId> { }(*key.interface) + 0x9e3779b9U + (result << 6U)
                    + (result >> 2U);
            result ^= std::hash<std::string> { }(key.name) + 0x9e3779b9U + (result << 6U)
                + (result >> 2U);
            return result;
        }
    };
    std::optional<MethodSelection> type_owned_method(
        const HIRType &owner, std::string_view name) const;
    std::vector<MethodSelection> receiver_methods(const HIRType &input, const Expr &selector) const;
    std::vector<MethodSelection> method_candidates(const HIRType &input, std::string_view name,
        std::optional<HIRType> interface = std::nullopt) const;
    mutable std::unordered_map<MethodCandidateKey, std::vector<MethodSelection>,
        MethodCandidateKeyHash>
        method_candidate_cache_;
    bool instance_visible(const InterfaceInstance &instance) const;
    std::optional<HIRType> check_method_call(const Expr &call, const Expr &selector,
        const MethodSelection &method, const std::vector<const Expr *> &arguments,
        const HIRType *receiver = nullptr);
    std::optional<std::pair<HIRType, HIRType>> explicit_instance(const Expr &expression);
    std::unordered_map<FunctionId, FunctionRef> function_sources_;

    [[nodiscard]] const TypeRef *lookup_type(std::string_view name, std::size_t file) const;
    [[nodiscard]] const TypeRef *lookup_type(const TypeExpr &syntax, std::size_t file) const;
    [[nodiscard]] const TypeRef *lookup_type(const Expr &syntax, std::size_t file) const;
    [[nodiscard]] const TypeRef *type_ref(const HIRType &type) const;
    struct FunctionAttributes {
        InlinePolicy inline_policy = InlinePolicy::Default;
        bool test_only = false;
    };
    FunctionAttributes check_function_attributes(const FuncDecl &function, std::size_t file);
    void collect_declarations();
    void index_declarations();
    void index_parameters();
    void index_method_parameters(
        const InterfaceMethod &method, const void *owner, std::size_t file);
    void prepare_query_signatures(const Expr &node, std::size_t file);
    GenericParameter::Kind classify_parameter(
        const HIRType &type, std::unordered_set<SymbolId> &active);
    GenericParameter::Kind classify_bound(const std::vector<TypeId> &bound);
    void bind_bound(GenericParameter &parameter, const std::vector<TypeId> &terms);
    TypeId member_type_id(const TypeDecl &owner, const TypeExpr &syntax);
    const HIRType &member_type(const TypeDecl &owner, const TypeExpr &syntax);
    void define_type(const TypeDecl *source, std::size_t file);
    struct ConditionBindings {
        std::unordered_set<const void *> bound_parameters;
        std::unordered_set<const void *> active_parameters;
        std::unordered_set<const TypeDecl *> active_types;
    };
    std::optional<ConditionBindings> condition_bindings_;
    void bind_condition_parameters(const void *source, std::size_t file,
        const std::vector<std::optional<ConstraintExpr>> &constraints);
    void bind_condition_type(const TypeDecl &source);
    void bind_condition_layout(TypeId type);
    void validate_imports();
    void validate_declarations();
    void validate_type_cycles();
    void bind_type_syntax();
    bool binding_syntax_ = false;
    unsigned constant_context_depth_ = 0;
    unsigned unevaluated_type_query_depth_ = 0;
    std::unordered_set<const TypeExpr *> active_type_queries_;
    void refresh_type_syntax(const TypeExpr &syntax);
    void refresh_type_syntax(const ConstraintExpr &syntax);
    void refresh_generic_syntax(const GenericArgumentSyntax &syntax);
    void refresh_expression_syntax(const Expr &expression);
    const TypeDecl *constant_primitive(HIRType type);
    std::optional<ConstantIntegerType> constant_integer_type(HIRType type);
    HIRType constant_type(const ConstantExpression &constant);
    ConstantExpression contextualize_constant(ConstantExpression value, const HIRType &target);
    bool constant_matches_type(const ConstantExpression &value, const HIRType &target);
    void check_constant_type(const HIRType &type, std::size_t file);
    const std::unordered_map<std::string, SymbolId> &current_parameters() const;
    const std::vector<std::string> &current_parameter_names() const;
    std::vector<std::pair<HIRType, std::size_t>> pending_constant_types_;
    struct ConstantQuery {
        const Expr *expression;
        std::size_t file;
        std::unordered_map<std::string, SymbolId> parameters;
        std::shared_ptr<ConstantExpression> value;
        enum class State { Pending, Active, Complete } state = State::Pending;
    };
    std::vector<ConstantQuery> constant_queries_;
    const std::unordered_map<std::string, SymbolId> *constant_parameters_ = nullptr;
    void resolve_constant_queries(const ConstantExpression &expression);
    const LocalBinding *local_binding(std::string_view name) const;
    const VarDecl *lookup_constant_binding(const Expr &expression) const;
    const VarDecl *constant_location_root(const Expr &expression) const;
    std::optional<ConstantExpression> resolve_const_binding(const VarRef &binding);
    std::optional<ConstantExpression> check_const_binding(const Expr &initializer,
        const std::optional<ConstraintExpr> &annotation, std::size_t file,
        const std::unordered_map<std::string, SymbolId> &parameters);
    std::optional<ConstantExpression> expression_constant(const Expr &expression);
    std::optional<CompileTimeValue> constant_value(const Expr &expression);
    std::optional<ConstantExpression> untyped_numeric(const Expr &expression);
    std::unordered_map<SymbolKey, VarRef, SymbolKeyHash> constant_bindings_;
    std::unordered_map<const VarDecl *, std::optional<ConstantExpression>> constant_values_;
    std::unordered_set<const VarDecl *> active_constants_;

    struct ConstantFrameBinding {
        std::optional<ConstantExpression> value;
        TypeId type { };
    };
    std::vector<std::unordered_map<std::string, HIRType>> type_capture_scopes_;
    std::unordered_map<std::string, GenericArgument> pending_type_captures_;
    bool collect_type_captures_ = false;
    [[nodiscard]] const HIRType *type_capture(std::string_view name) const;
    bool match_type_pattern(const TypeExpr &pattern, const HIRType &candidate, std::size_t file,
        const std::unordered_map<std::string, SymbolId> &parameters,
        std::unordered_map<std::string, GenericArgument> &captures, bool capture_position,
        bool outermost = false);
    [[nodiscard]] std::optional<ConstantExpression> check_switch_case_value(
        const Expr &expression, const HIRType &switch_type);
    std::vector<std::unordered_map<std::string, ConstantFrameBinding>> constant_frames_;
    bool executing_constant_ = false;
    bool defer_constant_applications_ = false;
    std::size_t constant_depth_ = 0;
    std::size_t constant_work_ = 0;
    std::size_t constant_memory_ = 0;
    ConstantEvaluationLimits constant_limits_;
    unsigned pointer_width_ = 64;
    std::unordered_map<const TypeDecl *, std::optional<std::uint64_t>> declaration_alignments_;
    std::unordered_map<const FieldDecl *, std::optional<std::uint64_t>> field_alignments_;
    std::unordered_map<const VarDecl *, std::optional<std::uint64_t>> object_alignments_;
    std::vector<std::pair<std::string, SourceSpan>> constant_trace_;
    bool charge_constant_work(std::size_t amount, SourceSpan span);
    bool charge_constant_value(const ConstantExpression &value, SourceSpan span);
    bool charge_constant_operation(ScalarOperator operation, const ConstantExpression &left,
        const ConstantExpression &right, SourceSpan span);
    std::optional<ConstantExpression> convert_constant_value(
        ConstantExpression value, const HIRType &target, SourceSpan span);
    std::unordered_map<std::string, std::optional<ConstantExpression>> constant_instances_;
    std::unordered_set<std::string> active_constant_instances_;
    std::optional<ConstantExpression> apply_generic_constant(const VarRef &binding,
        const Expr &application, std::size_t file,
        const std::unordered_map<std::string, SymbolId> &parameters);
    std::optional<std::vector<GenericArgument>> normalize_generic_constant_arguments(
        const VarDecl &declaration, const Expr &application, std::size_t file,
        const std::unordered_map<std::string, SymbolId> &parameters);
    std::vector<VarRef> generic_constant_declarations_;
    std::unordered_map<const VarDecl *, std::optional<ConstantExpression>> constant_contracts_;
    std::unordered_set<const VarDecl *> active_constant_contracts_;
    std::optional<ConstantExpression> generic_constant_contract(const VarRef &binding);
    std::optional<ConstantExpression> evaluate_generic_constant(
        const VarRef &binding, std::vector<GenericArgument> arguments, SourceSpan span);
    ConstantExpression specialize_constant_application(const ConstantExpression &application);
    const HIRType *constant_return_type_ = nullptr;
    std::optional<ConstantExpression> execute_constant_expression(
        const Expr &expression, const HIRType *expected = nullptr);
    struct ConstantBlockResult {
        enum class Flow { Next, Return, Break, Continue } flow = Flow::Next;
        std::optional<ConstantExpression> value;
    };
    ConstantBlockResult execute_constant_block(const std::vector<StmtPtr> &body);
    ConstantBlockResult execute_constant_statement(const Stmt &statement);
    ConstantBlockResult execute_constant_switch(const Stmt &statement);
    ConstantBlockResult execute_constant_while(const Stmt &statement);
    void execute_compile_error(const Expr &expression, std::size_t file,
        const std::unordered_map<std::string, SymbolId> &parameters);

    enum class ConstantContext { Required, Ordinary, Condition };
    std::optional<HIRType> infer_constant_type(
        const Expr &expression, const HIRType *expected = nullptr);
    std::optional<ConstantExpression> resolve_constant_syntax(const Expr &expression,
        std::size_t file, const std::unordered_map<std::string, SymbolId> &parameters,
        ConstantContext context = ConstantContext::Required, const HIRType *expected = nullptr);
    std::optional<std::uint64_t> alignment_value(const ExprPtr &expression, std::size_t file,
        const std::unordered_map<std::string, SymbolId> &parameters, SourceSpan span);
    std::optional<ConstantExpression> resolve_constant_projection_syntax(const Expr &expression,
        std::size_t file, const std::unordered_map<std::string, SymbolId> &parameters);
    std::optional<ConstantExpression> resolve_constant_operator_syntax(const Expr &expression,
        std::size_t file, const std::unordered_map<std::string, SymbolId> &parameters,
        ConstantContext context);
    std::optional<ConstantExpression> resolve_constant_value_syntax(const Expr &expression,
        std::size_t file, const std::unordered_map<std::string, SymbolId> &parameters,
        ConstantContext context, const HIRType *expected);
    std::optional<ConstantExpression> resolve_constant_slice_syntax(const Expr &expression,
        std::size_t file, const std::unordered_map<std::string, SymbolId> &parameters);
    std::optional<ConstantExpression> resolve_type_predicate(const Expr &expression,
        std::size_t file, const std::unordered_map<std::string, SymbolId> &parameters);
    HIRType resolve_type_syntax(const TypeExpr &syntax, std::size_t file,
        const std::unordered_map<std::string, SymbolId> &parameters);
    HIRType resolve_type_syntax(const ConstraintExpr &syntax, std::size_t file,
        const std::unordered_map<std::string, SymbolId> &parameters);
    HIRType resolve_typeof_expression(const Expr &expression, std::size_t file,
        const std::unordered_map<std::string, SymbolId> &parameters);
    [[nodiscard]] bool is_typeof_type_operand(const TypeExpr &syntax, std::size_t file,
        const std::unordered_map<std::string, SymbolId> &parameters) const;
    GenericArgument resolve_generic_syntax(const GenericArgumentSyntax &syntax, std::size_t file,
        const std::unordered_map<std::string, SymbolId> &parameters);
    HIRType type_of(const TypeExpr &syntax) const;
    HIRType type_of(const ConstraintExpr &syntax) const;
    std::vector<GenericArgument> generic_arguments_of(
        const std::vector<GenericArgumentSyntax> &syntax) const;
    HIRType builtin_type(const TypeDecl *declaration, std::string name) const;
    void visit_type_declaration(SymbolId name, std::unordered_map<SymbolId, int> &colors,
        std::unordered_set<SymbolId> &reported);
    void validate_type_decl(const TypeDecl &type, std::size_t file_index);
    void validate_effect_decl(const EffectDecl &effect, std::size_t file_index);
    void validate_func_decl(const FuncDecl &function, std::size_t file_index);
    void validate_effect_bound(const std::optional<std::vector<TypeExpr>> &effects,
        std::size_t file_index, const std::vector<std::string> &parameters);
    void validate_interface_constraint(const ConstraintExpr &constraint, std::size_t file_index);
    [[nodiscard]] bool interface_constraint(const HIRType &type) const;
    [[nodiscard]] bool satisfies_interface_constraint(
        const HIRType &type, const HIRType &constraint) const;
    void validate_pack_use(
        const HIRType &type, std::size_t file, SourceSpan span, SymbolId constrained = 0);
    void validate_type(const HIRType &type, std::size_t file_index,
        const std::vector<std::string> &parameters, bool constraint_position = false);
    [[nodiscard]] const TypeDecl &representation_decl(const TypeDecl &type) const;
    [[nodiscard]] bool representation_has_field(
        const TypeDecl &type, std::string_view field_name) const;

    void validate_function_bodies();
    void validate_effect_contracts();
    struct GenericCallEdge {
        const FuncDecl *callee = nullptr;
        std::vector<GenericArgument> arguments;
        std::vector<SourceSpan> origins;
    };
    void record_generic_call_edge(const FuncDecl &caller, const FuncDecl &callee,
        std::vector<GenericArgument> arguments, SourceSpan origin);
    void propagate_generic_summaries();
    void check_function(const FuncDecl &function, std::size_t file_index);
    void check_block(const std::vector<StmtPtr> &statements, bool create_scope);
    void check_statement(const Stmt &statement);
    std::optional<HIRType> check_variable(const VarDecl &declaration);
    const VarRef *lookup_global(const Expr &expression) const;
    std::optional<HIRType> check_global(const VarRef &global);
    void check_globals();
    [[nodiscard]] bool block_can_fall_through(
        const std::vector<StmtPtr> &statements, const CheckedExpressions &facts) const;
    [[nodiscard]] bool statement_can_fall_through(
        const Stmt &statement, const CheckedExpressions &facts) const;
    void add_local(const std::string &name, const HIRType &type, bool read_only = false);
    void add_function_parameter(const Parameter &parameter, const FuncDecl &function);
    void add_poisoned_local(const std::string &name);
    void check_condition(const Expr &expression);
    std::optional<bool> evaluate_condition(
        const ConstantExpression &value, SourceSpan span, std::string_view keyword);
    std::optional<ConstantExpression> control_constant(const Expr &expression);
    void check_conditional_statement(const Stmt &statement);
    void check_selected_block(const Stmt &statement, const std::vector<StmtPtr> *body);
    const SwitchCase *select_constant_case(const Stmt &statement, const ConstantExpression &value);
    void check_if_case(const Stmt &statement);
    [[nodiscard]] std::optional<EnumPatternInfo> check_enum_pattern(const EnumPattern &pattern,
        const HIRType &inspected, const TypeDecl &enum_type, std::string_view context);
    void check_return(const Stmt &statement);
    void check_switch(const Stmt &statement);
    void check_runtime_switch(const Stmt &statement);

    enum class ExpectedTypeDiagnosticOwner { Expression, Caller };
    std::optional<HIRType> infer_expression(const Expr &expression,
        const HIRType *expected = nullptr,
        ExpectedTypeDiagnosticOwner diagnostic_owner = ExpectedTypeDiagnosticOwner::Expression);
    bool depends_on_error(const Expr &expression) const;
    void check_error_dependencies(const Expr &expression);
    std::optional<HIRType> check_expression(const Expr &expression, const HIRType *expected);
    std::optional<HIRType> infer_name(const std::string &name, const HIRType *expected = nullptr,
        const std::vector<GenericArgumentSyntax> &generic_syntax = { });
    [[nodiscard]] bool is_local_name(const std::string &name) const;
    [[nodiscard]] bool is_location(const Expr &expression) const;
    [[nodiscard]] bool is_read_only_binding(const Expr &expression) const;
    [[nodiscard]] bool is_read_only(const Expr &expression) const;
    [[nodiscard]] std::optional<HIRType> conversion_target(const Expr &call) const;
    [[nodiscard]] const SelectorResolution &resolve_selector(
        const Expr &expression, std::size_t file_index) const;
    [[nodiscard]] const TypeDecl *declaration_for(const HIRType &type) const;
    [[nodiscard]] const TypeDecl *scalar_family(const HIRType &type) const;
    [[nodiscard]] bool is_scalar_value(const HIRType &type, const TypeDecl *kind) const;
    [[nodiscard]] bool is_integer_type(const HIRType &type) const;
    [[nodiscard]] HIRValueCategory classify_expression_category(
        const Expr &expression, const HIRType &type, const CheckedExpressions &facts) const;
    [[nodiscard]] std::size_t type_decl_file(const TypeDecl &declaration) const;
    std::optional<HIRType> infer_selector(const Expr &expression, const HIRType *expected);
    std::optional<TypeId> positional_element(const Expr &expression, const HIRType &owner);
    std::optional<HIRType> infer_index(const Expr &expression);
    std::optional<HIRType> infer_slice(const Expr &expression);
    std::optional<HIRType> infer_struct_literal(const Expr &expression);
    std::optional<HIRType> infer_array_literal(const Expr &expression);
    std::optional<HIRType> infer_unary(const Expr &expression);
    void resolve_equality(const Expr &expression);
    std::optional<HIRType> infer_binary(ScalarOperator operation, const Expr &left_expression,
        const Expr &right_expression, SourceSpan span, bool assignment = false);
    std::optional<HIRType> infer_call(const Expr &expression, const HIRType *expected);
    std::optional<HIRType> check_conversion(const Expr &call, const HIRType &target);
    std::optional<HIRType> infer_type_constructor_call(const Expr &call, const Expr &constructor);
    std::optional<HIRType> check_effect_operation_call(const Expr &expression,
        const EffectRef &effect, std::string_view operation_name,
        const std::vector<GenericArgumentSyntax> &generic_syntax,
        const std::vector<const Expr *> &arguments);
    std::optional<HIRType> infer_handle(const Expr &expression, const HIRType *expected);
    std::optional<HIRType> infer_catch(const Expr &expression, const HIRType *expected);
    std::optional<HIRType> check_handler_body(
        const std::vector<StmtPtr> &body, const HIRType *result_type);
    std::tuple<CheckedEffectDispatch, std::vector<HIRType>, bool> check_control(
        const HandlerSelection &selection, const InterfaceMethod &operation,
        const FunctionRef &member, const HIRType *result_type,
        const CheckedExpressions *previous = nullptr, const EffectOperationUse &use = { });
    EffectOperationUses operation_uses(const HandlerSelection &selection,
        const InterfaceMethod &operation, const FuncDecl &member);
    void check_handler_dispatches(const HandlerScope *scope = nullptr);
    std::optional<HIRType> infer_resume(const Expr &expression);
    void require_effect(const HIRType &effect, SourceSpan span, std::string_view operation = { },
        std::optional<std::size_t> arity = std::nullopt,
        const std::vector<GenericArgument> &arguments = { });
    void add_catch_dispatch(
        HandlerScope &scope, const HIRType &effect, const InterfaceMethod &operation);
    void require_operation_uses(
        const EffectOperationUses &effects, TypeSubstitution &substitution, SourceSpan span);
    CheckedEffectBounds checked_effect_bound(
        const FuncDecl &function, const EffectRequirements &escaping_effects, bool validate);
    void report_effect_bound(const FuncDecl &function, const EffectRequirements &requirements,
        TypeId effect, std::span<const HIRType> bound, std::string_view context);
    void require_function_effects(
        const FuncDecl &function, const std::vector<GenericArgument> &arguments, const Expr &call);
    std::optional<HIRType> infer_field(const Expr &expression);
    std::optional<HIRType> check_function_call(const Expr &call, const FuncDecl &function,
        const std::vector<const Expr *> &arguments,
        const std::vector<GenericArgument> &generic_arguments = { },
        std::optional<std::pair<const Expr *, HIRType>> implicit_first = std::nullopt);
    std::size_t function_instance(const FuncDecl &function, std::size_t arity,
        const std::vector<GenericArgument> &arguments = { });
    void defer_current_function();
    bool concrete_arguments(const std::vector<GenericArgument> &arguments);
    void select_function_instance(
        const Expr &call, const FuncDecl &function, const std::vector<GenericArgument> &arguments);
    std::unordered_set<const FuncDecl *> conditional_functions_;
    std::vector<GenericArgument> function_instance_arguments(
        const FuncDecl &function, const std::vector<GenericArgument> &arguments) const;
    [[nodiscard]] static CheckedExpressions body_environment(const CheckedExpressions &outer);
    bool valid_expansion_bindings(const Stmt &statement);
    void bind_expansion_index(const Stmt &statement, std::size_t index);
    void check_function_instances(const CheckedExpressions &baseline);
    HIRType signature_type(const TypeExpr &syntax) const;
    HIRType signature_type(const ConstraintExpr &syntax) const;
    void check_call_arguments(const Expr &call, const std::vector<const Expr *> &arguments,
        const std::vector<SemanticParameter> &parameters, bool c_variadic = false,
        std::optional<std::pair<const Expr *, HIRType>> implicit_first = std::nullopt);
    std::vector<CallArgumentComponent> expand_call_arguments(
        const Expr &call, const std::vector<const Expr *> &arguments);
    bool check_argument_count(const std::vector<const Expr *> &arguments, std::size_t expected);
    [[nodiscard]] HIRType qualified_variant_type(const SelectorResolution &resolved,
        const Expr &base, const Expr &expression, const HIRType *expected) const;
    std::optional<HIRType> check_variant_call(const VariantRef &reference,
        const std::vector<GenericArgument> &generic_arguments,
        const std::vector<const Expr *> &arguments, const HIRType *expected);

    [[nodiscard]] std::optional<HandlerSelection> select_handler(
        const HIRType &effect, SourceSpan span);

    [[nodiscard]] const TypeDecl *find_structure(const HIRType &type) const;
    [[nodiscard]] const TypeDecl *find_enum(const HIRType &type) const;
    [[nodiscard]] static const VariantDecl *find_variant(
        const TypeDecl &enum_type, std::string_view name);
    [[nodiscard]] HIRType substitute_payload(
        const HIRType &enum_type, const HIRType &payload) const;
    std::optional<std::vector<GenericArgument>> infer_function_arguments(const Expr &call,
        const FuncDecl &function, const std::vector<const Expr *> &arguments,
        const std::vector<GenericArgument> &explicit_arguments, const HIRType *expected);
    [[nodiscard]] HIRType bind_self(const HIRType &type, const HIRType &owner) const;
    void normalize_type_identity(HIRType &type) const;
    [[nodiscard]] HIRType resolve_alias(const HIRType &type) const;
    [[nodiscard]] TypeId resolved_type_id(const HIRType &type) const;
    [[nodiscard]] bool same_type(const HIRType &left, const HIRType &right) const;
    [[nodiscard]] bool equivalent_type(const HIRType &left, const HIRType &right) const;
    [[nodiscard]] bool contains_current_type_parameter(const HIRType &type) const;
    [[nodiscard]] bool is_current_type_parameter(const HIRType &type) const;
    [[nodiscard]] bool same_or_deferred_type(const HIRType &left, const HIRType &right);
    [[nodiscard]] bool numeric_or_deferred_type(const HIRType &type, bool floating = false);
    [[nodiscard]] bool is_numeric_type(const HIRType &type);
    [[nodiscard]] bool integer_or_deferred_type(const HIRType &type);
    [[nodiscard]] bool boolean_or_deferred_type(const HIRType &type);
    bool convert_expression(const Expr &expression, const HIRType &source, const HIRType &target);
    void record_type_constraint(const Constraint &predicate, SourceSpan span);

    std::vector<SourceFile> files_;
    std::unordered_map<std::string, ModuleId> module_ids_;
    std::vector<ModuleId> file_modules_;
    std::unordered_map<const ImportDecl *, ModuleId> import_modules_;
    bool test_mode_ = false;
    SourceBindings symbols_;
    std::vector<SymbolId> self_parameters_;
    mutable HIRTypeTable type_table_;
    // Core declarations are compiler-owned and are available without a module
    // import. They participate in ordinary type lookup just like source
    // declarations, but are never emitted as user source declarations.
    DiagnosticEngine diagnostics_;
    std::unordered_map<SymbolKey, TypeRef, SymbolKeyHash> types_;
    std::unordered_map<SymbolId, const TypeRef *> type_references_;
    std::unordered_map<SymbolId, const EffectRef *> effect_references_;
    std::unordered_map<SymbolKey, EffectRef, SymbolKeyHash> effects_;
    std::unordered_map<SymbolKey, FunctionRef, SymbolKeyHash> functions_;
    std::unordered_map<SymbolKey, VarRef, SymbolKeyHash> globals_;
    std::unordered_set<const VarDecl *> active_globals_;
    FuncDecl global_initializer_;
    std::unordered_set<SymbolKey, SymbolKeyHash> user_type_names_;
    std::unordered_set<SymbolKey, SymbolKeyHash> user_function_names_;
    std::unordered_set<SymbolKey, SymbolKeyHash> user_effect_names_;
    std::map<MemberKey, FunctionRef> methods_;
    struct ExcludedFunction {
        SymbolKey key;
        std::string owner;
        bool is_private;
    };
    std::vector<ExcludedFunction> excluded_functions_;
    std::vector<EffectImplementation> effect_implementations_;
    std::unordered_map<const InstanceSyntax *, std::size_t> effect_owners_;
    const TypeDecl *default_integer_type_ = nullptr;
    const TypeDecl *default_float_type_ = nullptr;
    const TypeDecl *bool_type_ = nullptr;
    TypeId byte_slice_type_ = 0;
    std::unordered_set<const TypeDecl *> scalar_types_;
    std::vector<std::unordered_map<std::string, ImportedSymbol>> imported_symbols_;
    std::vector<std::unordered_map<std::string, ModuleId>> module_aliases_;
    const FuncDecl *main_function_ = nullptr;
    std::size_t current_file_ = 0;
    const FuncDecl *current_function_ = nullptr;
    std::vector<std::unordered_map<std::string, LocalBinding>> scopes_;
    std::vector<std::shared_ptr<HandlerScope>> handler_scopes_;
    std::vector<std::pair<const CheckedHandlerScope *, TypeId>> disabled_handlers_;
    std::optional<HIRType> handler_result_type_;
    std::optional<HIRType> resume_argument_type_;
    bool inferring_handler_result_ = false;
    bool handler_result_undetermined_ = false;
    std::vector<HIRType> handler_result_candidates_;
    enum class BranchContext { Ordinary, Selected, Runtime };
    BranchContext branch_context_ = BranchContext::Ordinary;
    const Stmt *current_loop_ = nullptr;
    std::size_t expression_depth_ = 0;
    bool inferring_assignment_target_ = false;
    std::unordered_map<const Expr *, TypeId> solved_expression_types_;
    mutable std::unordered_map<const Expr *, SelectorResolution> selector_resolutions_;
    std::unordered_map<const Expr *, std::vector<GenericArgument>> solved_call_arguments_;
    std::unordered_map<const Expr *, std::vector<GenericArgument>> solved_method_arguments_;
    std::unordered_map<const Expr *, std::vector<GenericArgument>> solved_method_owner_arguments_;
    SourceSpan active_span_;
    std::unordered_map<const FuncDecl *, EffectRequirements> direct_effects_;
    std::unordered_map<const FuncDecl *, EffectRequirements> inferred_effects_;
    std::unordered_map<const FuncDecl *, std::vector<const FuncDecl *>> effect_dependencies_;
    std::unordered_map<const FuncDecl *, EffectOperationUses> direct_operation_uses_;
    std::unordered_map<const FuncDecl *, EffectOperationUses> inferred_operation_uses_;
    std::vector<HandlerSelection> handler_checks_;
    CheckedExpressions facts_;
    GenericBindings effect_arguments_;
    std::optional<std::size_t> variadic_arity_;
    std::vector<CheckedFunctionInstance> function_instances_;
    const CheckedExpressions *signature_facts_ = nullptr;
    const CheckedExpressions *template_facts_ = nullptr;
    std::vector<GenericParameter> active_generic_parameters_;
    std::vector<CheckedEffectDispatch> effect_dispatches_;
    const Expr *adapting_closure_ = nullptr;
    std::vector<std::pair<const Expr *, std::size_t>> active_closures_;
    std::vector<CheckedCatchDispatch> catch_dispatches_;
    std::unordered_map<const FuncDecl *, ConstraintSet> constraints_;
    std::unordered_map<const FuncDecl *, std::vector<GenericCallEdge>> generic_call_edges_;
    std::unordered_set<const Expr *> enum_variant_expressions_;
    std::unordered_set<const Expr *> local_value_expressions_;
    std::unordered_map<const GenericArgumentSyntax *, GenericArgument> checked_generic_arguments_;
};

} // namespace ryo::compiler
