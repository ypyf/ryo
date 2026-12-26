#include <ryo/compiler/type_checker.hpp>

#include <algorithm>
#include <deque>
#include <map>
#include <set>
#include <utility>

namespace ryo::compiler {
namespace {

// Resolve validity regions once, after typing. A binding's initializer extends
// its own temporaries; copying a reference never changes its referent's region.
class LifetimeResolver {
public:
    explicit LifetimeResolver(HIRProgram &program)
        : program_(program)
        , lifetimes_(program.lifetimes)
    {
    }

    void resolve()
    {
        lifetimes_ = { };
        lifetimes_.regions.push_back({ ObjectLifetime::Kind::Static, std::nullopt, { } });
        for (const auto &declaration : program_.declarations)
            if (declaration.kind == HIRDeclarationKind::Global)
                lifetimes_.declarations.emplace(declaration.id, 0);
        for (const auto &function : program_.functions) {
            const auto region = child(0, ObjectLifetime::Kind::Lexical, function.span);
            if (function.receiver)
                lifetimes_.declarations.emplace(function.receiver->declaration, region);
            for (const auto &parameter : function.parameters)
                lifetimes_.declarations.emplace(parameter.declaration, region);
            statements(function.body, region);
        }
        // Only an actual global binding requests program-duration storage.
        // Preserve initializer evaluation at its original point, including effects.
        DeclarationId next = 0;
        for (const auto &declaration : program_.declarations)
            next = std::max(next, declaration.id + 1);
        for (const auto &value : program_.expressions) {
            const auto found = lifetimes_.temporaries.find(value.id);
            if (found == lifetimes_.temporaries.end() || found->second != 0)
                continue;
            lifetimes_.global_temporaries.emplace(value.id, next);
            lifetimes_.declarations.emplace(next, 0);
            program_.declarations.push_back({ next++, HIRDeclarationKind::Global,
                "__bound_temporary_" + std::to_string(value.id), value.span.file_index,
                std::nullopt, value.type, value.span, false });
        }
    }

private:
    HIRProgram &program_;
    HIRObjectLifetimes &lifetimes_;

    LifetimeId child(LifetimeId parent, ObjectLifetime::Kind kind, SourceSpan span)
    {
        const auto id = static_cast<LifetimeId>(lifetimes_.regions.size());
        lifetimes_.regions.push_back({ kind, parent, span });
        return id;
    }

    void expression(NodeId id, LifetimeId evaluation, LifetimeId temporary)
    {
        if (!lifetimes_.expressions.emplace(id, evaluation).second)
            return;
        const auto &value = program_.expressions[id];
        if (value.location && value.location->root.kind == HIRLocationRoot::Kind::Temporary)
            lifetimes_.temporaries.try_emplace(*value.location->root.initializer, temporary);
        if (value.kind == HIRExpressionKind::FunctionAddress)
            lifetimes_.temporaries.try_emplace(value.id, temporary);
        for (const auto operand :
            { value.receiver, value.operand, value.left, value.right, value.index })
            if (operand)
                expression(*operand, evaluation, temporary);
        for (const auto &argument : value.arguments)
            expression(argument.value, evaluation, temporary);
        for (const auto &[field, entry] : value.field_values) {
            static_cast<void>(field);
            expression(entry, evaluation, temporary);
        }
        if (value.handler_entry)
            expression(*value.handler_entry, evaluation, temporary);
        for (const auto &clause : value.catch_clauses) {
            const auto arm = child(evaluation, ObjectLifetime::Kind::Lexical, value.span);
            for (const auto &parameter : clause.parameters)
                lifetimes_.declarations.emplace(parameter.declaration, arm);
            expression(clause.body, arm, temporary);
        }
        if (!value.body.empty()) {
            const auto body = child(evaluation, ObjectLifetime::Kind::Lexical, value.span);
            statements(value.body, body, temporary);
        }
    }

    void statements(const std::vector<NodeId> &body, LifetimeId lexical,
        std::optional<LifetimeId> result_lifetime = std::nullopt)
    {
        for (const auto id : body) {
            const auto &statement = program_.statements[id];
            if (statement.binding)
                lifetimes_.declarations.emplace(statement.binding->declaration, lexical);
            if (statement.expansion_input)
                lifetimes_.declarations.emplace(statement.expansion_input->declaration, lexical);
            const auto evaluation
                = child(lexical, ObjectLifetime::Kind::FullExpression, statement.span);
            auto temporary = evaluation;
            if (statement.kind == HIRStatementKind::Local
                || statement.kind == HIRStatementKind::Defer)
                temporary = lexical;
            if (statement.is_initialization && statement.expression) {
                const auto &target = program_.expressions[*statement.expression];
                if (target.location && target.location->root.kind == HIRLocationRoot::Kind::Global)
                    temporary = 0;
            }
            if (result_lifetime && id == body.back()
                && statement.kind == HIRStatementKind::Expression)
                temporary = *result_lifetime;
            // Pattern bindings use the scrutinee through the selected arm.
            const auto branch_parent
                = statement.kind == HIRStatementKind::Switch ? evaluation : lexical;
            if (statement.expression)
                expression(*statement.expression, evaluation, temporary);
            if (statement.second_expression)
                expression(*statement.second_expression, evaluation, temporary);
            if (!statement.body.empty())
                statements(statement.body,
                    child(branch_parent, ObjectLifetime::Kind::Lexical, statement.span));
            if (!statement.else_body.empty())
                statements(statement.else_body,
                    child(branch_parent, ObjectLifetime::Kind::Lexical, statement.span));
            for (const auto &clause : statement.cases) {
                const auto arm
                    = child(branch_parent, ObjectLifetime::Kind::Lexical, statement.span);
                if (clause.binding)
                    lifetimes_.declarations.emplace(clause.binding->declaration, arm);
                statements(clause.body, arm);
            }
            for (const auto &iteration : statement.expansion) {
                const auto arm
                    = child(branch_parent, ObjectLifetime::Kind::Lexical, statement.span);
                if (iteration.item)
                    lifetimes_.declarations.emplace(iteration.item->declaration, arm);
                const auto binding_evaluation
                    = child(arm, ObjectLifetime::Kind::FullExpression, statement.span);
                if (iteration.item_value)
                    expression(*iteration.item_value, binding_evaluation, arm);
                statements(iteration.body, arm);
            }
        }
    }
};

// Pointer-bearing values name abstract storage roots. Contents and projections are
// conservatively joined: copying a value copies its references, whereas taking
// its address names its own storage. Keeping that distinction matters for &local
// passed through a helper, and for aggregates containing borrowed references.
enum class RootKind { Local, Parameter, Temporary, External };
using Root = std::pair<RootKind, std::uint32_t>;
using References = std::set<Root>;

bool merge(References &into, const References &from)
{
    const auto size = into.size();
    into.insert(from.begin(), from.end());
    return size != into.size();
}

struct Summary {
    std::set<std::size_t> captured;
    std::set<std::size_t> returned;
    bool returns_environment = false;
    bool operator==(const Summary &) const = default;
};

class LifetimeChecker {
public:
    explicit LifetimeChecker(const HIRProgram &program, bool closures_only = false)
        : program_(program)
        , closures_only_(closures_only)
        , contains_references_(program.types.records.size(), -1)
    {
        for (const auto &function : program.functions)
            functions_.emplace(function.id, &function);
    }

    std::vector<DiagnosticRecord> check()
    {
        std::deque<FunctionId> pending;
        std::set<FunctionId> queued;
        for (const auto &function : program_.functions)
            if (!function.external_symbol) {
                pending.push_back(function.id);
                queued.insert(function.id);
            }
        // Least fixed point, including recursive calls. Unknown/native calls
        // capture every pointer-bearing argument; no body is guessed from a name.
        while (!pending.empty()) {
            const auto id = pending.front();
            pending.pop_front();
            queued.erase(id);
            const auto summary = analyze(*functions_.at(id));
            if (summaries_[id] == summary)
                continue;
            summaries_[id] = summary;
            for (const auto caller : callers_[id])
                if (queued.insert(caller).second)
                    pending.push_back(caller);
        }
        diagnosing_ = true;
        for (const auto &function : program_.functions)
            if (!function.external_symbol)
                analyze(function);
        return std::move(diagnostics_);
    }

private:
    const HIRProgram &program_;
    bool closures_only_;
    std::vector<int> contains_references_;
    std::map<FunctionId, const HIRFunction *> functions_;
    std::map<FunctionId, Summary> summaries_;
    std::map<FunctionId, std::set<FunctionId>> callers_;
    const HIRFunction *function_ = nullptr;
    std::map<Root, References> contents_;
    References captured_;
    References returned_;
    std::map<Root, SourceSpan> capture_sites_;
    std::vector<DiagnosticRecord> diagnostics_;
    std::set<std::pair<std::size_t, std::size_t>> diagnosed_;
    bool changed_ = false;
    bool diagnosing_ = false;

    bool contains_references(TypeId id)
    {
        id = program_.types.resolve_alias(id);
        auto &cached = contains_references_.at(id);
        if (cached >= 0)
            return cached != 0;
        cached = 0;
        const auto &type = program_.types.records[id];
        if (type.kind == HIRType::Kind::Function || type.kind == HIRType::Kind::Pointer
            || type.kind == HIRType::Kind::Slice
            || TypeAnalysis(program_.types).inspect(id).dependent)
            cached = 1;
        else if (type.kind == HIRType::Kind::Tuple) {
            for (const auto &component : type.arguments)
                cached |= contains_references(component.type_id());
        } else if (type.kind == HIRType::Kind::Array)
            cached = contains_references(type.arguments.front().type_id());
        else if (type.underlying)
            cached = contains_references(*type.underlying);
        else {
            for (const auto &field : type.fields)
                cached |= contains_references(field.type);
            for (const auto &variant : type.variants)
                if (variant.payload)
                    cached |= contains_references(*variant.payload);
        }
        return cached != 0;
    }

    [[nodiscard]] References reachable(References roots) const
    {
        std::vector<Root> pending(roots.begin(), roots.end());
        while (!pending.empty()) {
            const auto root = pending.back();
            pending.pop_back();
            if (const auto found = contents_.find(root); found != contents_.end())
                for (const auto &next : found->second)
                    if (roots.insert(next).second)
                        pending.push_back(next);
        }
        return roots;
    }

    [[nodiscard]] bool outlives(LifetimeId owner, LifetimeId use) const
    {
        while (use != owner && use != 0)
            use = *program_.lifetimes.regions[use].parent;
        return use == owner;
    }

    [[nodiscard]] std::optional<LifetimeId> object_lifetime(Root root) const
    {
        if (root.first == RootKind::Local) {
            const auto found = program_.lifetimes.declarations.find(root.second);
            if (found != program_.lifetimes.declarations.end())
                return found->second;
        }
        if (root.first == RootKind::Temporary) {
            const auto found = program_.lifetimes.temporaries.find(root.second);
            if (found != program_.lifetimes.temporaries.end())
                return found->second;
        }
        return std::nullopt;
    }

    void require_lifetime(
        const References &references, std::optional<LifetimeId> destination, SourceSpan span)
    {
        if (!diagnosing_)
            return;
        for (const auto &root : reachable(references)) {
            if (closures_only_
                && (root.first != RootKind::Temporary
                    || program_.expressions[root.second].kind
                        != HIRExpressionKind::FunctionAddress))
                continue;
            const auto lifetime = object_lifetime(root);
            if (!lifetime || *lifetime == 0 || (destination && outlives(*lifetime, *destination)))
                continue;
            if (diagnosed_.emplace(span.file_index, span.begin_offset).second)
                diagnostics_.push_back({ span.file_index, span,
                    closures_only_ ? "closure cannot escape its defining scope"
                                   : "cannot prove referenced object outlives its use or escape",
                    { program_.lifetimes.regions[*lifetime].span } });
            return;
        }
    }

    void capture(const References &references, SourceSpan span)
    {
        merge(captured_, references);
        for (const auto &root : references)
            capture_sites_.try_emplace(root, span);
        require_lifetime(references, std::nullopt, span);
    }

    References read(const References &locations, TypeId type)
    {
        if (!contains_references(type))
            return { };
        References result;
        for (const auto &root : locations) {
            if (root.first == RootKind::Parameter || root.first == RootKind::External)
                result.insert(root);
            merge(result, contents_[root]);
        }
        return result;
    }

    void store(const References &locations, const References &value, SourceSpan span)
    {
        // Copies retain the lifetime dependencies of their referenced storage.
        for (const auto &root : locations) {
            require_lifetime(value, object_lifetime(root), span);
            changed_ |= merge(contents_[root], value);
            if (root.first == RootKind::Parameter || root.first == RootKind::External)
                capture(value, span);
        }
        if (locations.empty())
            capture(value, span);
    }

    References location(NodeId id)
    {
        const auto &expression = program_.expressions[id];
        if (!expression.location)
            return { { RootKind::External, 0 } };
        const auto &path = *expression.location;
        References roots;
        switch (path.root.kind) {
        case HIRLocationRoot::Kind::Temporary: {
            const auto initial = *path.root.initializer;
            const auto value = evaluate(initial);
            const Root root { RootKind::Temporary, initial };
            changed_ |= merge(contents_[root], value);
            roots.insert(root);
            break;
        }
        case HIRLocationRoot::Kind::Indirect:
            roots = evaluate(*path.root.pointer_value);
            require_lifetime(roots, program_.lifetimes.expressions.at(id), expression.span);
            break;
        case HIRLocationRoot::Kind::Global:
            roots.insert({ RootKind::External, *path.root.declaration + 1 });
            break;
        default:
            roots.insert({ RootKind::Local, *path.root.declaration });
            break;
        }
        auto type = path.root_type;
        for (const auto &projection : path.projections) {
            const auto &record = program_.types.records[program_.types.resolve_alias(type)];
            if (projection.kind == HIRLocationProjection::Kind::Index) {
                if (record.kind == HIRType::Kind::Slice)
                    roots = read(roots, type);
                evaluate(*projection.index);
                type = record.arguments.front().type_id();
            } else if (projection.kind == HIRLocationProjection::Kind::TupleElement) {
                type = record.arguments[projection.declaration].type_id();
            } else if (projection.kind == HIRLocationProjection::Kind::Field) {
                const auto field = std::ranges::find(
                    record.fields, projection.declaration, &HIRField::declaration);
                if (field != record.fields.end())
                    type = field->type;
            } else {
                const auto variant = std::ranges::find(
                    record.variants, projection.declaration, &HIRVariant::declaration);
                if (variant != record.variants.end() && variant->payload)
                    type = *variant->payload;
            }
        }
        return roots;
    }

    References call(const HIRExpression &expression, const std::vector<References> &arguments)
    {
        const Summary *summary = nullptr;
        if (expression.kind == HIRExpressionKind::Call && expression.resolved_call
            && expression.resolved_call->kind == HIRCallTarget::Kind::Function) {
            const auto callee = expression.resolved_call->function;
            if (functions_.contains(callee) && !functions_.at(callee)->external_symbol) {
                callers_[callee].insert(function_->id);
                summary = &summaries_[callee];
            }
        }
        References result;
        for (std::size_t index = 0; index < arguments.size(); ++index) {
            if (!summary || summary->captured.contains(index))
                capture(arguments[index], expression.span);
            if (!summary || summary->returned.contains(index))
                merge(result, reachable(arguments[index]));
        }
        if (!summary)
            result.insert({ RootKind::External, 0 });
        return result;
    }

    References evaluate(NodeId id, bool deferred = false)
    {
        const auto &expression = program_.expressions[id];
        if (expression.kind == HIRExpressionKind::FunctionAddress
            && program_.types.records[program_.types.resolve_alias(expression.type)].kind
                == HIRType::Kind::Function) {
            References result { { RootKind::Temporary, id } };
            for (auto capture : expression.captures)
                merge(result, contents_[{ RootKind::Local, capture }]);
            return result;
        }
        if (expression.kind == HIRExpressionKind::AddressOf)
            return location(*expression.operand);
        if ((expression.kind == HIRExpressionKind::Read
                || expression.kind == HIRExpressionKind::Dereference
                || expression.kind == HIRExpressionKind::Index)
            && expression.location) {
            auto value = read(location(id), expression.type);
            require_lifetime(value, program_.lifetimes.expressions.at(id), expression.span);
            return value;
        }

        References result;
        const auto append = [&](std::optional<NodeId> child) {
            if (child)
                merge(result, evaluate(*child));
        };
        append(expression.receiver);
        append(expression.operand);
        append(expression.left);
        append(expression.right);
        append(expression.index);
        for (const auto &[field, value] : expression.field_values) {
            static_cast<void>(field);
            merge(result, evaluate(value));
        }
        std::vector<References> arguments;
        if (expression.receiver)
            arguments.push_back(evaluate(*expression.receiver));
        for (const auto &argument : expression.arguments) {
            auto value = evaluate(argument.value);
            merge(result, value);
            arguments.push_back(std::move(value));
        }
        if (deferred)
            require_lifetime(result, program_.lifetimes.expressions.at(id), expression.span);
        switch (expression.kind) {
        case HIRExpressionKind::Call:
        case HIRExpressionKind::Perform:
            result = call(expression, arguments);
            break;
        case HIRExpressionKind::IndirectCall:
            result = call(expression, arguments);
            if (expression.operand) {
                for (auto root : evaluate(*expression.operand)) {
                    if (root.first == RootKind::Temporary) {
                        const auto &origin = program_.expressions[root.second];
                        if (origin.kind == HIRExpressionKind::FunctionAddress
                            && origin.resolved_call) {
                            const auto callee = origin.resolved_call->function;
                            callers_[callee].insert(function_->id);
                            if (!summaries_[callee].returns_environment)
                                continue;
                        }
                    }
                    result.insert(root);
                }
            }
            break;
        case HIRExpressionKind::Catch:
            for (const auto &clause : expression.catch_clauses) {
                for (const auto &parameter : clause.parameters)
                    contents_[{ RootKind::Local, parameter.declaration }].insert(
                        { RootKind::External, 0 });
                merge(result, evaluate(clause.body));
            }
            break;
        case HIRExpressionKind::Resume:
            // A resumption can communicate its argument to unknown suspended code.
            capture(result, expression.span);
            result.insert({ RootKind::External, 0 });
            break;
        case HIRExpressionKind::Handle:
            // Handler state is accessible through dynamically dispatched effects.
            if (expression.handler_entry) {
                const auto entry = *expression.handler_entry;
                const auto &provider = program_.expressions[entry];
                if (program_.types.records[program_.types.resolve_alias(provider.type)].kind
                    == HIRType::Kind::Function)
                    require_lifetime(
                        evaluate(entry), program_.lifetimes.expressions.at(id), provider.span);
                else if (!closures_only_)
                    capture(evaluate(entry), provider.span);
            }
            [[fallthrough]];
        case HIRExpressionKind::Block:
            if (!expression.body.empty()) {
                for (std::size_t index = 0; index < expression.body.size(); ++index) {
                    const auto &statement = program_.statements[expression.body[index]];
                    if (index + 1 == expression.body.size()
                        && statement.kind == HIRStatementKind::Expression && statement.expression)
                        merge(result, evaluate(*statement.expression));
                    else
                        check_statement(statement);
                }
            }
            break;
        default:
            break;
        }
        return contains_references(expression.type) ? result : References { };
    }

    void check_statement(const HIRStatement &statement)
    {
        References value;
        if (statement.kind == HIRStatementKind::Assignment) {
            const auto target = location(*statement.expression);
            store(target, evaluate(*statement.second_expression), statement.span);
            return;
        }
        if (statement.expression)
            value = evaluate(*statement.expression, statement.kind == HIRStatementKind::Defer);
        if (statement.kind == HIRStatementKind::Local && statement.binding)
            store({ { RootKind::Local, statement.binding->declaration } }, value, statement.span);
        if (statement.kind == HIRStatementKind::CompileTimeExpansion && statement.expansion_input)
            store({ { RootKind::Local, statement.expansion_input->declaration } }, value,
                statement.span);
        if (statement.kind == HIRStatementKind::Return
            || statement.kind == HIRStatementKind::Complete) {
            require_lifetime(value, std::nullopt, statement.span);
            merge(returned_, value);
        }
        // A pattern binding copies references without extending their lifetime.
        for (const auto &clause : statement.cases) {
            if (clause.binding)
                store({ { RootKind::Local, clause.binding->declaration } }, value, statement.span);
            check_statements(clause.body);
        }
        for (const auto &iteration : statement.expansion) {
            if (iteration.item && iteration.item_value)
                store({ { RootKind::Local, iteration.item->declaration } },
                    evaluate(*iteration.item_value), statement.span);
            check_statements(iteration.body);
        }
        check_statements(statement.body);
        check_statements(statement.else_body);
    }

    void check_statements(const std::vector<NodeId> &body)
    {
        for (const auto id : body)
            check_statement(program_.statements[id]);
    }

    Summary analyze(const HIRFunction &function)
    {
        function_ = &function;
        contents_.clear();
        captured_.clear();
        returned_.clear();
        capture_sites_.clear();
        std::size_t index = 0;
        const auto parameter = [&](const HIRParameter &parameter) {
            if (contains_references(parameter.type))
                contents_[{ RootKind::Local, parameter.declaration }].insert(
                    { RootKind::Parameter, static_cast<std::uint32_t>(index) });
            ++index;
        };
        if (function.receiver)
            parameter(*function.receiver);
        for (const auto &entry : function.parameters)
            parameter(entry);
        // Monotone joins account for loops, branch aliases and writes after an
        // address has been exposed. No arbitrary iteration bound drops facts.
        do {
            changed_ = false;
            check_statements(function.body);
        } while (changed_);
        for (const auto &[root, span] : capture_sites_)
            require_lifetime({ root }, std::nullopt, span);
        Summary result;
        for (const auto &root : reachable(captured_))
            if (root.first == RootKind::Parameter)
                result.captured.insert(root.second);
        for (const auto &root : reachable(returned_)) {
            if (root.first == RootKind::Parameter)
                result.returned.insert(root.second);
            if (root.first == RootKind::Local
                && std::ranges::any_of(function.captures, [&](const HIRParameter &capture) {
                       return capture.declaration == root.second;
                   }))
                result.returns_environment = true;
        }
        return result;
    }
};

} // namespace

void resolve_object_lifetimes(HIRProgram &program) { LifetimeResolver(program).resolve(); }

std::vector<DiagnosticRecord> check_object_lifetimes(const HIRProgram &program, bool closures_only)
{
    return LifetimeChecker(program, closures_only).check();
}

} // namespace ryo::compiler
