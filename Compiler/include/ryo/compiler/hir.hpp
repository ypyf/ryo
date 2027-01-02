#pragma once

#include <functional>

#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <variant>
#include <vector>

#include <ryo/compiler/constant_expression.hpp>
#include <ryo/compiler/constraints.hpp>
#include <ryo/compiler/parser.hpp>
#include <ryo/compiler/type_layout.hpp>

namespace ryo::compiler {

struct HIRField {
    DeclarationId declaration = 0;
    std::string name = { };
    TypeId type = 0;
    bool is_private = false;
    std::optional<std::uint64_t> declared_alignment = std::nullopt;
    std::shared_ptr<const ConstantExpression> declared_alignment_expression = nullptr;
    SourceSpan span = { };
};

struct HIRVariant {
    DeclarationId declaration = 0;
    std::string name = { };
    std::optional<TypeId> payload = std::nullopt;
    std::optional<ConstantExpression> value = std::nullopt;
    SourceSpan span = { };
};

struct HIRInterfaceMethod {
    std::string name = { };
    bool is_suspending = false;
    std::vector<GenericParameter> generic_parameters = { };
    ConstraintSet constraints = { };
    std::vector<TypeId> parameter_types = { };
    std::vector<bool> variadic = { };
    std::optional<TypeId> return_type = std::nullopt;
    std::vector<TypeId> uses_bounds = { };
    SourceSpan span = { };
};

struct HIRType {
    enum class EffectKind {
        Ordinary,
        Error,
    };
    enum class Kind {
        Named,
        CFunction,
        Function,
        Pointer,
        Slice,
        Array,
        Tuple,
        Common,
        Never,
        Void,
        Inference
    } kind = Kind::Named;
    std::string name = { };
    std::vector<GenericArgument> arguments = { };
    SourceSpan span = { };
    SymbolId symbol = 0;
    SymbolId effect_declaration = 0;
    EffectKind effect_kind = EffectKind::Ordinary;
    SymbolId parameter = 0;
    TypeId id = 0;
    DeclarationId declaration = 0;
    bool definition_complete = false;
    std::vector<GenericParameter> parameters = { };
    ConstraintSet constraints = { };
    std::optional<TypeLayoutFacts> layout = std::nullopt;
    std::vector<HIRField> fields = { };
    std::vector<HIRVariant> variants = { };
    std::vector<HIRInterfaceMethod> interface_methods = { };
    std::vector<TypeId> embedded_interfaces = { };
    std::optional<TypeId> underlying = std::nullopt;
    std::optional<TypeId> enum_underlying = std::nullopt;
    TypeDecl::Kind declaration_kind = TypeDecl::Kind::Struct;

    [[nodiscard]] bool is_newtype() const
    {
        return kind == Kind::Named && declaration_kind == TypeDecl::Kind::NewType
            && !fields.empty();
    }

    [[nodiscard]] bool is_record() const
    {
        return (kind == Kind::Named && declaration_kind == TypeDecl::Kind::Struct) || is_newtype();
    }

    bool c_layout = false;
    std::optional<std::uint64_t> declared_alignment = std::nullopt;
    std::shared_ptr<const ConstantExpression> declared_alignment_expression = nullptr;
    std::optional<ConstantExpression> array_length = std::nullopt;
    bool read_only = false;
    std::vector<TypeId> function_effects = { };
    bool c_variadic = false;
    // The final tuple component is a type parameter to splice at substitution.
    bool tuple_pack = false;
};

[[nodiscard]] inline bool is_unit_type(const HIRType &type)
{
    return type.kind == HIRType::Kind::Tuple && type.arguments.empty();
}

// The checker publishes a graph free of local inference variables to HIR and MIR.
// Child types are IDs in this table; no record owns a recursive type tree.
[[nodiscard]] bool compatible_shape(const HIRType &a, const HIRType &b, bool conversion = false);
class HIRTypeTable {
public:
    std::deque<HIRType> records;
    std::function<ConstantExpression(HIRTypeTable &, const ConstantExpression &)>
        constant_application;
    std::vector<DiagnosticRecord> constant_diagnostics;

    TypeId intern(const HIRType &type);
    // Publish a nominal definition; existing instances are refreshed at the
    // next completion boundary. Interning alone only establishes type identity.
    TypeId define(HIRType type);
    void complete_instance(TypeId id);
    void complete_instances();
    [[nodiscard]] std::optional<unsigned> float_type(TypeId id) const;
    [[nodiscard]] std::optional<ConstantIntegerType> integer_type(TypeId id) const;
    [[nodiscard]] bool implicitly_convertible(TypeId source, TypeId target) const;
    TypeId pointer_type(TypeId element, bool read_only = false);
    TypeId slice_type(TypeId element, bool read_only = false);
    [[nodiscard]] bool is_byte_slice(TypeId id) const;
    [[nodiscard]] bool is_byte_array(TypeId id) const;
    [[nodiscard]] std::string common_type_error(TypeId id) const;
    [[nodiscard]] TypeId resolve_alias(TypeId id) const;
    [[nodiscard]] bool incomplete(TypeId id) const;
    [[nodiscard]] bool equivalent(TypeId left, TypeId right) const;
    [[nodiscard]] std::string display(TypeId id) const;
    [[nodiscard]] std::vector<std::string> validate() const;

private:
    using NodeKey = std::tuple<HIRType::Kind, SymbolId, SymbolId, SymbolId, HIRType::EffectKind,
        std::string, std::vector<std::variant<TypeId, std::string>>, std::optional<std::string>,
        bool, bool, bool, std::vector<TypeId>>;
    std::map<NodeKey, TypeId> nodes_;
    std::unordered_map<SymbolId, TypeId> definitions_;
    struct InstanceState {
        std::size_t revision = 0;
        bool completing = false;
    };
    std::unordered_map<TypeId, InstanceState> instance_states_;
    std::vector<TypeId> instances_;
    std::size_t definition_revision_ = 1;
    std::size_t next_instance_ = 0;
};

struct ResolvedType {
    TypeId type;
};
struct UnresolvedType {
    TypeId type;
};
struct FailedType {
    TypeId type, cause;
};
using TypeComputationResult = std::variant<ResolvedType, UnresolvedType, FailedType>;

// Inference keeps the entire term, including unresolved or failed subexpressions.
inline TypeId type_term(const TypeComputationResult &result)
{
    return std::visit([](const auto &value) { return value.type; }, result);
}

class TypeNormalizer {
public:
    explicit TypeNormalizer(HIRTypeTable &types)
        : types_(types)
    {
    }
    [[nodiscard]] TypeComputationResult common(TypeId left, TypeId right);
    // Rewriting proceeds bottom-up. Keep the symbolic node for later substitutions.
    TypeId rebuild(const HIRType &type);

private:
    TypeId common_node(TypeId left, TypeId right);
    HIRTypeTable &types_;
};

struct TypeProperties {
    bool pending_common = false;
    bool rigid = false;
    bool dependent = false;
    bool inference = false;
    TypeComputationResult computation;
};

// Translate semantic type identities between independently owned type graphs.
// Declaration and parameter symbols are stable; table indices are not.
class TypeImport {
public:
    TypeImport(const HIRTypeTable &source, HIRTypeTable &target)
        : source_(source)
        , target_(target)
    {
    }
    TypeId apply(TypeId source);
    ConstantExpression constant(ConstantExpression value);
    [[nodiscard]] bool imported_inference() const { return imported_inference_; }
    TypeImport reverse(HIRTypeTable &original) const;

private:
    bool imported_inference_ = false;
    const HIRTypeTable &source_;
    HIRTypeTable &target_;
    std::unordered_map<TypeId, TypeId> results_;
};

// Queries share one traversal cache over a stable type graph.
class TypeAnalysis {
public:
    explicit TypeAnalysis(const HIRTypeTable &types)
        : types_(types)
    {
    }
    const TypeProperties &inspect(TypeId id);
    TypeProperties inspect(const ConstantExpression &expression);

private:
    const HIRTypeTable &types_;
    std::unordered_map<TypeId, TypeProperties> results_;
};

// A binding environment and its memoized traversal cover one substitution operation.
class TypeSubstitution {
public:
    explicit TypeSubstitution(HIRTypeTable &types, GenericBindings bindings = { })
        : types_(types)
        , bindings_(std::move(bindings))
    {
    }
    TypeSubstitution(HIRTypeTable &types, const std::vector<SymbolId> &parameters,
        const std::vector<GenericArgument> &arguments);
    // Replace each listed parameter with the same type. The parameter storage
    // must outlive this substitution operation.
    TypeSubstitution(HIRTypeTable &types, std::span<const SymbolId> parameters, TypeId replacement)
        : types_(types)
        , replaced_parameters_(parameters)
        , replacement_type_(replacement)
    {
    }
    TypeId apply(TypeId source);
    HIRType apply(const HIRType &type);
    GenericArgument argument(const GenericArgument &source);
    std::vector<Implements> expand(Implements bound);
    ConstantExpression constant(const ConstantExpression &expression);

private:
    HIRTypeTable &types_;
    GenericBindings bindings_;
    std::span<const SymbolId> replaced_parameters_;
    TypeId replacement_type_ = 0;
    std::unordered_map<TypeId, TypeId> results_;
    bool defer_constant_applications_ = false;
};

} // namespace ryo::compiler
