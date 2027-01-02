#include <ryo/compiler/interface_instances.hpp>
#include <ryo/compiler/type_solver.hpp>

#include <algorithm>
#include <set>

namespace ryo::compiler {

TypeId TypeSolution::resolve(TypeId id) const
{
    if (const auto found = resolved_.find(id); found != resolved_.end())
        return found->second;
    TypeId result;
    if (const auto found = bindings_.find(id); found != bindings_.end()) {
        result = resolve(found->second);
    } else {
        const auto canonical = types_->resolve_alias(id);
        const auto &original = types_->records[canonical];
        if (original.kind == HIRType::Kind::Inference)
            return id;
        if (original.arguments.empty() && original.function_effects.empty()
            && !original.array_length)
            return canonical;
        auto type = original;
        for (auto &effect : type.function_effects)
            effect = resolve(effect);
        for (auto &argument : type.arguments)
            argument = argument.is_type() ? GenericArgument { resolve(argument.type_id()) }
                                          : GenericArgument { resolve(argument.constant()) };
        if (type.array_length)
            type.array_length = resolve(*type.array_length);
        result = TypeNormalizer(*types_).rebuild(type);
    }
    resolved_.emplace(id, result);
    return result;
}

ConstantExpression TypeSolution::resolve(const ConstantExpression &expression) const
{
    // Constant bindings can themselves contain sizeof/alignof over inferred types.
    const auto resolve_types
        = [&](ConstantExpression value, const auto &self) -> ConstantExpression {
        if (value.type_operand)
            value.type_operand = resolve(*value.type_operand);
        if (value.result_type)
            value.result_type = resolve(*value.result_type);
        if (value.kind == ConstantExpression::Kind::Aggregate)
            value.aggregate_type = resolve(value.aggregate_type);
        for (auto &argument : value.argument_types)
            if (argument)
                argument = resolve(*argument);
        if (value.left)
            value.left = std::make_shared<const ConstantExpression>(self(*value.left, self));
        if (value.right)
            value.right = std::make_shared<const ConstantExpression>(self(*value.right, self));
        for (auto &element : value.elements)
            element = std::make_shared<const ConstantExpression>(self(*element, self));
        return value;
    };
    return TypeSubstitution(*types_, GenericBindings { })
        .constant(resolve_types(constants.resolve(expression), resolve_types));
}

void TypeSolution::bind(TypeId variable, TypeId type)
{
    bindings_.insert_or_assign(variable, type);
    resolved_.clear();
}

void TypeSolution::solve_constants()
{
    constants.solve();
    resolved_.clear();
}

TypeId TypeSolver::variable()
{
    HIRType type;
    type.kind = HIRType::Kind::Inference;
    return types_.intern(type);
}

void TypeSolver::equate(TypeId left, TypeId right, std::size_t origin)
{
    equations_.push_back({ left, right, origin });
}

void TypeSolver::coerce(TypeId source, TypeId target, std::size_t origin)
{
    equations_.push_back({ source, target, origin, Equation::Kind::Coerce });
}

void TypeSolver::additive(TypeId result, TypeId left, TypeId right, std::size_t origin)
{
    equations_.push_back({ left, right, origin, Equation::Kind::Additive, result });
}

void TypeSolver::require_type(const ConstraintPayload &payload, std::size_t origin)
{
    if (const auto *unary = std::get_if<UnaryTypeConstraint>(&payload)) {
        requirements_.emplace_back(*unary, origin);
        return;
    }
    const auto &b = std::get<BinaryTypeConstraint>(payload);
    switch (b.kind) {
    case BinaryTypeConstraint::Kind::Equal:
        return equate(b.left, b.right, origin);
    case BinaryTypeConstraint::Kind::Convertible:
        return coerce(b.left, b.right, origin);
    case BinaryTypeConstraint::Kind::EqualityComparable:
        return require_equality_comparable(b.left, b.right, origin);
    }
}

void TypeSolver::require_numeric(TypeId term, std::size_t origin, bool floating)
{
    using Kind = UnaryTypeConstraint::Kind;
    requirements_.emplace_back(
        UnaryTypeConstraint(floating ? Kind::Floating : Kind::Numeric, term), origin);
}

void TypeSolver::require_integer(TypeId term, std::size_t origin)
{
    requirements_.emplace_back(
        UnaryTypeConstraint(UnaryTypeConstraint::Kind::Integer, term), origin);
}

void TypeSolver::require_pointer(TypeId term, std::size_t origin)
{
    requirements_.emplace_back(
        UnaryTypeConstraint(UnaryTypeConstraint::Kind::Pointer, term), origin);
}

void TypeSolver::require_nil_compatible(TypeId term, std::size_t origin)
{
    requirements_.emplace_back(
        UnaryTypeConstraint(UnaryTypeConstraint::Kind::NilCompatible, term), origin);
}

void TypeSolver::require_equality_comparable(TypeId left, TypeId right, std::size_t origin)
{
    comparisons_.push_back({ left, right, origin });
}

TypeSolution TypeSolver::unify(Unification mode) const
{
    TypeSolution solution(types_);
    solution.constants = constants;
    const auto kind = [&](TypeId id) { return types_.records[id].kind; };
    const auto occurs = [&](TypeId variable, TypeId term) {
        std::unordered_set<TypeId> visited;
        const auto visit = [&](TypeId id, const auto &self) -> bool {
            id = solution.resolve(id);
            if (id == variable)
                return true;
            const auto &type = types_.records[id];
            if ((type.arguments.empty() && type.function_effects.empty())
                || !visited.insert(id).second)
                return false;
            if (std::ranges::any_of(
                    type.function_effects, [&](TypeId effect) { return self(effect, self); }))
                return true;
            return std::ranges::any_of(type.arguments, [&](const GenericArgument &arg) {
                return arg.is_type() && self(arg.type_id(), self);
            });
        };
        return visit(term, visit);
    };
    const auto add_constraint
        = [&](BinaryTypeConstraint::Kind kind, TypeId left, TypeId right, std::size_t origin) {
              solution.constraints.add(
                  BinaryTypeConstraint(kind, solution.resolve(left), solution.resolve(right)),
                  origins.at(origin), types_);
          };
    const auto unify = [&](TypeId left, TypeId right, std::size_t origin, const auto &self,
                           bool conversion = false) -> void {
        left = solution.resolve(left);
        right = solution.resolve(right);
        if (left == right || kind(left) == HIRType::Kind::Never
            || kind(right) == HIRType::Kind::Never)
            return;
        if (kind(left) == HIRType::Kind::Inference || kind(right) == HIRType::Kind::Inference) {
            if (kind(right) == HIRType::Kind::Inference)
                std::swap(left, right);
            if (occurs(left, right))
                solution.errors.push_back(
                    { origins.at(origin), TypeConstraintError::Kind::Conflict, left, right });
            else
                solution.bind(left, right);
            return;
        }
        const auto &a = types_.records[left];
        const auto &b = types_.records[right];
        if (a.parameter || b.parameter || a.kind == HIRType::Kind::Common
            || b.kind == HIRType::Kind::Common) {
            add_constraint(BinaryTypeConstraint::Kind::Equal, left, right, origin);
            return;
        }
        if (mode == Unification::InstanceOverlap && (a.tuple_pack || b.tuple_pack)
            && a.kind == HIRType::Kind::Tuple && b.kind == HIRType::Kind::Tuple) {
            // An open tail can absorb any remaining components. Compare the
            // mandatory positions even inside nested tuples and contracts.
            const auto x = a.arguments.size() - a.tuple_pack;
            const auto y = b.arguments.size() - b.tuple_pack;
            if ((!a.tuple_pack && x < y) || (!b.tuple_pack && y < x))
                solution.errors.push_back(
                    { origins.at(origin), TypeConstraintError::Kind::Conflict, left, right });
            else
                for (std::size_t i = 0; i < std::min(x, y); ++i)
                    self(a.arguments[i].type_id(), b.arguments[i].type_id(), origin, self);
            return;
        }
        if (!compatible_shape(a, b, conversion)) {
            solution.errors.push_back(
                { origins.at(origin), TypeConstraintError::Kind::Conflict, left, right });
            return;
        }
        if (a.array_length && b.array_length)
            solution.constants.equate(*a.array_length, *b.array_length, origin);
        for (std::size_t i = 0; i < a.arguments.size(); ++i) {
            const auto x = a.arguments[i];
            const auto y = b.arguments[i];
            if (x.is_type() != y.is_type())
                solution.errors.push_back(
                    { origins.at(origin), TypeConstraintError::Kind::Conflict, left, right });
            else if (x.is_type())
                self(x.type_id(), y.type_id(), origin, self);
            else
                solution.constants.equate(x.constant(), y.constant(), origin);
        }
    };
    // Preserve the complete conversion operands when structural inference fails.
    const auto unify_conversion
        = [&](TypeId left, TypeId right, const Equation &equation, bool conversion = false) {
              const auto first_error = solution.errors.size();
              unify(left, right, equation.origin, unify, conversion);
              for (auto i = first_error; i < solution.errors.size(); ++i) {
                  auto &error = solution.errors[i];
                  if (error.kind == TypeConstraintError::Kind::Conflict) {
                      error.kind = TypeConstraintError::Kind::NotConvertible;
                      error.subject = equation.left;
                      error.other = equation.right;
                  }
              }
          };
    for (const auto &equation : equations_)
        if (equation.kind == Equation::Kind::Equal)
            unify(equation.left, equation.right, equation.origin, unify);

    // Product shape supplies component contexts before initializer conversions.
    for (const auto &equation : equations_) {
        if (equation.kind != Equation::Kind::Coerce)
            continue;
        const auto left = solution.resolve(equation.left);
        const auto right = solution.resolve(equation.right);
        if (kind(left) == HIRType::Kind::Tuple && kind(right) == HIRType::Kind::Tuple)
            unify_conversion(left, right, equation);
    }

    // Exact signature evidence precedes conversions and literal defaulting.
    std::unordered_set<TypeId> unknown_arguments;
    for (const auto variable : argument_variables) {
        const auto resolved = solution.resolve(variable);
        if (kind(resolved) == HIRType::Kind::Inference)
            unknown_arguments.insert(resolved);
    }
    std::vector<Equation> inference;
    for (const auto &equation : equations_) {
        if (equation.kind != Equation::Kind::Coerce || conversion_sources.contains(equation.left))
            continue;
        const auto source = solution.resolve(equation.left);
        const auto target = solution.resolve(equation.right);
        if ((unknown_arguments.contains(target) && kind(source) != HIRType::Kind::Inference
                && kind(source) != HIRType::Kind::Common)
            || (unknown_arguments.contains(source) && kind(target) != HIRType::Kind::Inference
                && kind(target) != HIRType::Kind::Common))
            inference.push_back({ source, target, equation.origin });
    }
    for (const auto &equation : inference)
        unify(equation.left, equation.right, equation.origin, unify);

    // Keep additions and argument conversions in dependency order. A generic
    // call may consume a pointer offset and supply the base of the next one.
    // Contextual constants still wait for signature evidence.
    std::vector<const Equation *> conversions;
    for (const auto &equation : equations_)
        if (equation.kind == Equation::Kind::Additive
            || (equation.kind == Equation::Kind::Coerce
                && !conversion_sources.contains(equation.left)))
            conversions.push_back(&equation);
    for (const auto &equation : equations_)
        if (equation.kind == Equation::Kind::Coerce && conversion_sources.contains(equation.left))
            conversions.push_back(&equation);
    std::vector<std::pair<TypeId, TypeId>> numeric_contexts;
    for (const auto *conversion : conversions) {
        const auto &equation = *conversion;
        if (equation.kind == Equation::Kind::Additive) {
            const auto left = solution.resolve(equation.left);
            const bool offset = kind(left) == HIRType::Kind::Pointer;
            const auto selected = offset
                ? left
                : type_term(TypeNormalizer(types_).common(left, solution.resolve(equation.right)));
            unify(equation.result, selected, equation.origin, unify);
            if (kind(selected) == HIRType::Kind::Common)
                numeric_contexts.emplace_back(selected, equation.result);
            using Kind = UnaryTypeConstraint::Kind;
            solution.constraints.add(UnaryTypeConstraint(offset ? Kind::Integer : Kind::Numeric,
                                         offset ? equation.right : equation.result),
                origins.at(equation.origin), types_);
            continue;
        }
        auto source = solution.resolve(equation.left);
        auto target = solution.resolve(equation.right);
        if (const auto alternative = conversion_sources.find(equation.left);
            alternative != conversion_sources.end() && kind(target) == HIRType::Kind::Inference) {
            for (const auto &requirement : comparisons_) {
                const auto left = solution.resolve(requirement.left);
                const auto right = solution.resolve(requirement.right);
                const auto other = left == target ? right : right == target ? left : target;
                if (types_.implicitly_convertible(alternative->second, other)) {
                    unify(target, other, equation.origin, unify);
                    target = solution.resolve(target);
                }
            }
        }
        if (const auto alternative = conversion_sources.find(equation.left);
            alternative != conversion_sources.end() && kind(target) == kind(alternative->second)) {
            source = alternative->second;
            solution.bind(equation.left, source);
        }
        const auto &a = types_.records[source];
        const auto &b = types_.records[target];
        if ((a.kind == HIRType::Kind::Inference || b.kind == HIRType::Kind::Inference)
            && a.kind != HIRType::Kind::Common && b.kind != HIRType::Kind::Common) {
            unify_conversion(source, target, equation);
            continue;
        }
        if (a.kind == HIRType::Kind::Pointer && b.kind == HIRType::Kind::Slice
            && (!a.read_only || b.read_only)) {
            const auto &pointee = types_.records[a.arguments.front().type_id()];
            if (pointee.kind == HIRType::Kind::Array) {
                unify_conversion(
                    pointee.arguments.front().type_id(), b.arguments.front().type_id(), equation);
                continue;
            }
        }
        if (a.kind == b.kind && (a.kind == HIRType::Kind::Pointer || a.kind == HIRType::Kind::Slice)
            && (!a.read_only || b.read_only)) {
            // A valid directed conversion does not equate its component types.
            if (types_.implicitly_convertible(source, target))
                continue;
            unify_conversion(
                a.arguments.front().type_id(), b.arguments.front().type_id(), equation);
            continue;
        }
        if (a.kind == b.kind && a.symbol == b.symbol && a.effect_declaration == b.effect_declaration
            && a.effect_kind == b.effect_kind && a.parameter == b.parameter && a.name == b.name
            && a.kind != HIRType::Kind::Common)
            unify_conversion(source, target, equation, true);
        else
            add_constraint(
                BinaryTypeConstraint::Kind::Convertible, source, target, equation.origin);
    }
    std::set<std::pair<TypeId, TypeId>> contextualized;
    TypeAnalysis contextual_types(types_);
    const auto contextualize = [&](TypeId term, TypeId context, const auto &self) -> void {
        const auto value = solution.resolve(term);
        context = solution.resolve(context);
        if (!contextual_types.inspect(value).inference
            || !contextualized.emplace(value, context).second)
            return;
        if (kind(value) == HIRType::Kind::Inference) {
            if (kind(context) != HIRType::Kind::Inference && !occurs(value, context))
                solution.bind(value, context);
        } else if (kind(value) == HIRType::Kind::Common) {
            const auto &arguments = types_.records[value].arguments;
            const auto a = solution.resolve(arguments[0].type_id());
            const auto b = solution.resolve(arguments[1].type_id());
            self(a, kind(b) == HIRType::Kind::Inference ? context : b, self);
            self(b, kind(a) == HIRType::Kind::Inference ? context : a, self);
        }
    };
    for (const auto &equation : equations_) {
        if (equation.kind == Equation::Kind::Additive)
            continue;
        contextualize(equation.left, equation.right, contextualize);
        contextualize(equation.right, equation.left, contextualize);
    }
    for (const auto &[common, result] : numeric_contexts)
        contextualize(common, result, contextualize);
    for (const auto &requirement : comparisons_) {
        const auto select_conversion = [&](TypeId term, TypeId other) {
            const auto alternative = conversion_sources.find(term);
            if (alternative != conversion_sources.end()
                && types_.implicitly_convertible(alternative->second, solution.resolve(other)))
                solution.bind(term, alternative->second);
        };
        select_conversion(requirement.left, requirement.right);
        select_conversion(requirement.right, requirement.left);
    }
    // Equality relates ordered operands without equating their types. Only
    // primitive contexts constrain unresolved literal/pointer operands here.
    for (const auto &requirement : comparisons_) {
        const auto left = solution.resolve(requirement.left);
        const auto right = solution.resolve(requirement.right);
        const auto context = [&](TypeId value, TypeId other) {
            if (types_.integer_type(other) || types_.float_type(other)
                || types_.records[other].kind == HIRType::Kind::Pointer)
                contextualize(value, other, contextualize);
        };
        context(left, right);
        context(right, left);
        if (!instances_
            || (!contextual_types.inspect(solution.resolve(left)).inference
                && !contextual_types.inspect(solution.resolve(right)).inference))
            continue;
        const auto bound = instances_->equality_bound(types_, solution.resolve(right));
        if (!bound)
            continue;
        const auto matches = instances_->find(types_, bound, solution.resolve(left));
        if (matches.size() != 1)
            continue;
        const auto &match = matches.front();
        const auto &instance = instances_->entries[match.instance];
        GenericBindings bindings;
        for (std::size_t i = 0; i < instance.parameters.size(); ++i)
            bindings.bind(instance.parameters[i].symbol, match.arguments[i]);
        TypeSubstitution substitution(types_, std::move(bindings));
        const auto target = substitution.apply(instance.target_type);
        const auto interface = substitution.apply(instance.interface_type);
        unify(left, target, requirement.origin, unify);
        unify(right, types_.records[interface].arguments.front().type_id(), requirement.origin,
            unify);
    }
    solution.solve_constants();
    for (const auto origin : solution.constants.conflicts)
        solution.errors.push_back(
            { origins.at(origin), TypeConstraintError::Kind::ConstantConflict });
    return solution;
}

TypeSolution TypeSolver::solve_constraints(
    TypeSolution solution, TypeId default_integer, bool finalize) const
{
    if (!solution.errors.empty())
        return solution;
    using Unary = UnaryTypeConstraint::Kind;
    using Binary = BinaryTypeConstraint::Kind;
    if (finalize) {
        const auto default_terms = [&](bool floating, TypeId fallback) {
            for (const auto &[term, origin] : requirements_) {
                if (floating ? term.kind != Unary::Floating
                             : term.kind != Unary::Integer && term.kind != Unary::Numeric)
                    continue;
                const auto resolved = solution.resolve(term.subject);
                if (types_.records[resolved].kind == HIRType::Kind::Inference)
                    solution.bind(resolved, fallback);
            }
        };
        if (default_float)
            default_terms(true, *default_float);
        default_terms(false, default_integer);
    }
    auto pending = std::move(solution.constraints);
    for (const auto &[term, origin] : requirements_)
        pending.add(term, origins.at(origin), types_);
    for (const auto &comparison : comparisons_)
        pending.add(
            BinaryTypeConstraint(Binary::EqualityComparable, comparison.left, comparison.right),
            origins.at(comparison.origin), types_);
    pending.transform(
        types_, [&](TypeId t) { return solution.resolve(t); },
        [&](const ConstantExpression &value) { return solution.resolve(value); });
    solution.constraints = { };
    ConstraintEvaluator evaluator(types_, instances_);
    std::unordered_map<TypeId, std::size_t> failures;
    for (const auto &constraint : type_queries(pending)) {
        // Each semantic requirement is checked once; diagnostics retain all origins.
        const auto result = evaluator.evaluate(constraint);
        if (result.satisfied())
            continue;
        const auto *binary = std::get_if<BinaryTypeConstraint>(&constraint.payload);
        if (const auto *dependencies = result.deferred(); dependencies
            && (!finalize || !dependencies->inference || dependencies->pending_common
                || (binary && binary->kind == Binary::EqualityComparable))) {
            solution.constraints.add(constraint.payload, constraint.origins, types_);
            continue;
        }
        const auto failure = result.failure() ? result.failure()->failed_common : std::nullopt;
        if (failure) {
            const auto [found, inserted] = failures.try_emplace(*failure, solution.errors.size());
            if (inserted)
                solution.errors.push_back(
                    { constraint.origins, TypeConstraintError::Kind::NoCommonType, failure });
            else {
                auto &sources = solution.errors[found->second].origins;
                for (const auto &span : constraint.origins)
                    if (std::ranges::none_of(sources, [&](const SourceSpan &source) {
                            return source.file_index == span.file_index
                                && source.begin_offset == span.begin_offset
                                && source.end_offset == span.end_offset;
                        }))
                        sources.push_back(span);
            }
            continue;
        }
        using Error = TypeConstraintError::Kind;
        if (binary) {
            const auto kind = binary->kind == Binary::Convertible ? Error::NotConvertible
                : binary->kind == Binary::EqualityComparable      ? Error::NonEqualityComparable
                                                                  : Error::Conflict;
            solution.errors.push_back({ constraint.origins, kind, binary->left, binary->right });
            continue;
        }
        const auto &unary = std::get<UnaryTypeConstraint>(constraint.payload);
        const auto kind = [&] {
            switch (unary.kind) {
            case Unary::Integer:
                return Error::NonInteger;
            case Unary::Numeric:
                return Error::NonNumeric;
            case Unary::Floating:
                return Error::NonFloating;
            case Unary::Pointer:
                return result.failure() ? Error::NonPointer : Error::UndeterminedPointer;
            case Unary::Complete:
                return Error::Incomplete;
            case Unary::NilCompatible:
                return result.failure() ? Error::NonNilCompatible
                                        : Error::UndeterminedNilCompatible;
            }
            std::unreachable();
        };
        solution.errors.push_back({ constraint.origins, kind(), unary.subject });
    }
    return solution;
}

} // namespace ryo::compiler
