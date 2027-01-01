#pragma once

#include <ryo/compiler/hir.hpp>
#include <ryo/compiler/interface_instances.hpp>

namespace ryo::compiler {

enum class InlinePolicy : std::uint8_t { Default, Hint, Always, Never };

// The checking phase owns the correspondence between source declarations and
// semantic symbols. HIR/MIR retain only the symbol identities.
struct SourceBindings {
    std::unordered_map<const TypeDecl *, SymbolId> types;
    std::unordered_map<const EffectDecl *, SymbolId> effects;
    std::unordered_map<SymbolId, const TypeDecl *> type_sources;
    std::unordered_map<SymbolId, const EffectDecl *> effect_sources;
    std::unordered_map<const void *, std::vector<SymbolId>> parameters;
    std::unordered_map<const void *, std::unordered_map<std::string, SymbolId>> scopes;
    std::unordered_map<SymbolId, GenericParameter> generic_parameters;
    std::unordered_map<const Parameter *, SymbolId> constant_parameters;
    std::unordered_map<const FuncDecl *, FunctionId> functions;
    std::unordered_map<const FuncDecl *, InlinePolicy> inline_policies;
    std::unordered_map<SymbolId, ConstraintSet> bounds;
    void append_bounds(ConstraintSet &target, const std::vector<GenericParameter> &parameters,
        const HIRTypeTable &types) const
    {
        for (const auto &parameter : parameters)
            if (const auto it = bounds.find(parameter.symbol); it != bounds.end())
                for (const auto &predicate : it->second.entries())
                    target.add(predicate.payload, predicate.origins, types);
    }
    InterfaceInstances instances;
    SymbolId next = 1;

    SymbolId add(const TypeDecl *source)
    {
        const auto [entry, inserted] = types.emplace(source, next);
        if (inserted)
            type_sources.emplace(next++, source);
        return entry->second;
    }
    SymbolId add(const EffectDecl *source)
    {
        const auto [entry, inserted] = effects.emplace(source, next);
        if (inserted)
            effect_sources.emplace(next++, source);
        return entry->second;
    }
    SymbolId id(const TypeDecl *source) const { return types.at(source); }
    SymbolId id(const EffectDecl *source) const { return effects.at(source); }
};

// Module loading resolves each symbol-import path to a canonical module identity.
using ModuleBindings = std::unordered_map<const ImportDecl *, std::string>;

} // namespace ryo::compiler
