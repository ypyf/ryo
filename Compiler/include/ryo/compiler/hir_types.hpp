#pragma once

#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <ryo/compiler/parser.hpp>
#include <ryo/compiler/type_layout.hpp>

namespace ryo::compiler {

using TypeId = std::uint32_t;
using DeclarationId = std::uint32_t;
using SymbolId = std::uint32_t;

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

struct HIRType {
    enum class Kind { Named, Pointer, Slice, Unit, Never } kind = Kind::Named;
    std::string name;
    std::vector<TypeId> arguments = { };
    SourceSpan span;
    SymbolId symbol = 0;
    SymbolId effect_declaration = 0;
    SymbolId parameter = 0;
    TypeId id = 0;
    DeclarationId declaration = 0;
    std::vector<SymbolId> parameters = { };
    std::vector<std::optional<TypeId>> parameter_constraints = { };
    std::optional<TypeLayoutFacts> layout = std::nullopt;
    std::vector<HIRField> fields = { };
    std::vector<HIRVariant> variants = { };
    std::vector<HIRInterfaceMethod> interface_methods = { };
    std::vector<TypeId> embedded_interfaces = { };
    std::optional<TypeId> underlying = std::nullopt;
    TypeDecl::Kind declaration_kind = TypeDecl::Kind::Struct;
};

// One type graph is built during checking and carried through HIR and MIR.
// Child types are IDs in this table; no record owns a recursive type tree.
class HIRTypeTable {
public:
    std::deque<HIRType> records;

    TypeId intern(HIRType type);
    void complete_instances();
    TypeId substitute(TypeId id, const std::unordered_map<SymbolId, TypeId> &bindings);
    TypeId substitute(
        TypeId type, const std::vector<SymbolId> &parameters, const std::vector<TypeId> &arguments);
    HIRType substitute(const HIRType &type, const std::vector<SymbolId> &parameters,
        const std::vector<TypeId> &arguments);
    [[nodiscard]] TypeId resolve_alias(TypeId id) const;
    [[nodiscard]] bool equivalent(TypeId left, TypeId right) const;
    [[nodiscard]] std::string display(TypeId id) const;
    [[nodiscard]] std::vector<std::string> validate() const;
};

} // namespace ryo::compiler
