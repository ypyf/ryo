#include <ryo/compiler/core.hpp>
#include <ryo/compiler/primitives.hpp>
#include <ryo/compiler/semantic.hpp>

#include <algorithm>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace ryo::compiler {
namespace {

struct SpanScope {
    SourceSpan &active;
    SourceSpan previous;
    ~SpanScope() { active = previous; }
};

[[nodiscard]] TypeExpr unit_type()
{
    return TypeExpr { TypeExpr::Kind::Unit, { }, { }, { } };
}

[[nodiscard]] TypeExpr never_type()
{
    return TypeExpr { TypeExpr::Kind::Never, { }, { }, { } };
}

[[nodiscard]] TypeExpr named_type(std::string name)
{
    TypeExpr type;
    type.kind = TypeExpr::Kind::Named;
    type.name = std::move(name);
    return type;
}

[[nodiscard]] TypeExpr builtin_type(const TypeDecl *declaration, std::string name)
{
    TypeExpr type = named_type(std::move(name));
    type.declaration = declaration;
    return type;
}

} // namespace

SemanticAnalyzer::SemanticAnalyzer(const std::vector<SourceFile> &files)
    : files_(files)
{
    const auto &core = core_declarations();
    for (const auto &type : core) {
        types_.emplace(type.name, TypeRef { &type, 0 });
        type_parameter_counts_.emplace(type.name, type.parameters.size());
        const auto *primitive = core_primitive(type);
        if (primitive == nullptr)
            continue;
        if (primitive->copy)
            copy_markers_.insert(&type);
        if (primitive->layout.scalar_bits.has_value()
            || primitive->layout.scalar_boolean)
            scalar_types_.insert(&type);
        if (primitive->default_integer)
            default_integer_type_ = &type;
        if (primitive->boolean)
            bool_type_ = &type;
        if (primitive->string)
            string_type_ = &type;
    }
    copy_interface_ = &core.back();
}

SemanticResult SemanticAnalyzer::analyze()
{
    collect_declarations();
    validate_type_cycles();
    validate_declarations();
    validate_function_bodies();
    record_type_references();
    if (main_count_ == 0) {
        report(0, "compilation unit must define exactly one `main` function");
    } else if (main_count_ > 1) {
        report(main_file_, "compilation unit must define exactly one `main` function");
    }
    std::unordered_map<const Expr *, HIRValueCategory> expression_categories;
    for (const auto &[expression, type] : expression_types_) {
        expression_categories.emplace(expression,
            classify_expression_category(*expression, type));
    }
    auto typed = make_hir_program(files_, expression_types_, expression_categories,
        expression_type_arguments_, resolved_type_references_);
    return SemanticResult { std::move(diagnostics_), std::move(typed) };
}

void SemanticAnalyzer::record_type_reference(const TypeExpr &type,
    const std::vector<std::string> &parameters)
{
    if (type.kind == TypeExpr::Kind::Named
        && std::find(parameters.begin(), parameters.end(), type.name) == parameters.end()) {
        if (const auto *declaration = declaration_for(type); declaration != nullptr) {
            resolved_type_references_.insert_or_assign(&type, declaration);
        }
    }
    for (const auto &argument : type.arguments) {
        record_type_reference(argument, parameters);
    }
}

void SemanticAnalyzer::record_type_references()
{
    for (const auto &file : files_) {
        for (const auto &top : file.declarations) {
            if (const auto *type = std::get_if<TypeDecl>(&top.value)) {
                for (const auto &constraint : type->parameter_constraints) {
                    if (constraint.has_value())
                        record_type_reference(*constraint, type->parameters);
                }
                for (const auto &field : type->fields) {
                    record_type_reference(field.type, type->parameters);
                }
                for (const auto &variant : type->variants) {
                    if (variant.payload.has_value()) {
                        record_type_reference(*variant.payload, type->parameters);
                    }
                }
                if (type->underlying.has_value()) {
                    record_type_reference(*type->underlying, type->parameters);
                }
                for (const auto &method : type->interface_methods) {
                    for (const auto &parameter : method.parameters) {
                        record_type_reference(parameter.type, type->parameters);
                    }
                    if (method.return_type.has_value()) {
                        record_type_reference(*method.return_type, type->parameters);
                    }
                }
                for (const auto &embedded : type->embedded_interfaces) {
                    record_type_reference(embedded, type->parameters);
                }
            } else {
                const auto &function = std::get<FuncDecl>(top.value);
                if (function.receiver.has_value()) {
                    record_type_reference(function.receiver->type, function.type_parameters);
                }
                for (const auto &parameter : function.parameters) {
                    record_type_reference(parameter.type, function.type_parameters);
                }
                for (const auto &constraint : function.type_parameter_constraints) {
                    if (constraint.has_value()) {
                        record_type_reference(*constraint, function.type_parameters);
                    }
                }
                if (function.return_type.has_value()) {
                    record_type_reference(*function.return_type, function.type_parameters);
                }
            }
        }
    }
}

HIRValueCategory SemanticAnalyzer::classify_expression_category(const Expr &expression,
    const TypeExpr &type) const
{
    const bool enum_variant = enum_variant_expressions_.contains(&expression);
    const bool is_heap_allocation = expression.kind == Expr::Kind::Call
        && !expression.children.empty()
        && expression.children.front()->kind == Expr::Kind::Name
        && expression.children.front()->value == "new";
    if (is_heap_allocation)
        return HIRValueCategory::Owned;

    const bool is_location = expression.kind == Expr::Kind::Name
        || (expression.kind == Expr::Kind::Selector && !enum_variant)
        || (expression.kind == Expr::Kind::Unary && expression.value == "*");
    if (is_location)
        return HIRValueCategory::Location;
    if (type.kind == TypeExpr::Kind::Never)
        return HIRValueCategory::Never;
    if (type.kind == TypeExpr::Kind::Borrow)
        return HIRValueCategory::SharedBorrow;
    if (type.kind == TypeExpr::Kind::MutableBorrow)
        return HIRValueCategory::MutableBorrow;
    return is_copy_type(type) ? HIRValueCategory::Copy : HIRValueCategory::Owned;
}

void SemanticAnalyzer::report(std::size_t file_index, std::string message, SourceSpan span)
{
    if (span.end_offset <= span.begin_offset)
        span = active_span_;
    diagnostics_.push_back({ file_index, span, std::move(message) });
}

void SemanticAnalyzer::collect_declarations()
{
    for (std::size_t file_index = 0; file_index < files_.size(); ++file_index) {
        for (const auto &top : files_[file_index].declarations) {
            if (const auto *type = std::get_if<TypeDecl>(&top.value)) {
                if (user_type_names_.contains(type->name)
                    || functions_.contains(type->name)) {
                    report(file_index, "duplicate top-level declaration `" + type->name + "`");
                } else {
                    types_.insert_or_assign(type->name, TypeRef { type, file_index });
                    type_parameter_counts_.insert_or_assign(type->name, type->parameters.size());
                    user_type_names_.insert(type->name);
                }
                continue;
            }

            const auto &function = std::get<FuncDecl>(top.value);
            if (function.receiver.has_value()) {
                const auto receiver_name = receiver_base_name(function.receiver->type);
                if (!receiver_name.empty()) {
                    const auto key = receiver_name + "." + function.name;
                    if (!methods_.emplace(key, FunctionRef { &function, file_index }).second) {
                        report(file_index, "duplicate method `" + function.name + "`");
                    }
                }
            } else {
                if (user_function_names_.contains(function.name)
                    || types_.contains(function.name)
                    || functions_.contains(function.name)) {
                    report(file_index, "duplicate top-level declaration `" + function.name + "`");
                } else {
                    functions_.emplace(function.name, FunctionRef { &function, file_index });
                    user_function_names_.insert(function.name);
                }
                if (function.name == "main") {
                    if (main_count_ == 0) {
                        main_file_ = file_index;
                    }
                    ++main_count_;
                }
            }
        }
    }
}

std::string SemanticAnalyzer::receiver_base_name(const TypeExpr &type)
{
    if (type.kind == TypeExpr::Kind::Borrow || type.kind == TypeExpr::Kind::MutableBorrow
        || type.kind == TypeExpr::Kind::Pointer || type.kind == TypeExpr::Kind::Named) {
        return type.name;
    }
    return { };
}

void SemanticAnalyzer::validate_declarations()
{
    for (std::size_t file_index = 0; file_index < files_.size(); ++file_index) {
        for (const auto &top : files_[file_index].declarations) {
            if (const auto *type = std::get_if<TypeDecl>(&top.value)) {
                validate_type_decl(*type, file_index);
            } else {
                validate_func_decl(std::get<FuncDecl>(top.value), file_index);
            }
        }
    }
}

void SemanticAnalyzer::validate_type_cycles()
{
    std::unordered_map<std::string, int> colors;
    std::unordered_set<std::string> reported;
    for (const auto &[name, reference] : types_) {
        static_cast<void>(reference);
        visit_type_declaration(name, colors, reported);
    }

    std::unordered_map<std::string, std::vector<std::string>> graph;
    for (const auto &[name, reference] : types_) {
        const auto &declaration = *reference.declaration;
        if (declaration.kind != TypeDecl::Kind::Interface)
            continue;
        auto &edges = graph[name];
        const auto add_references = [&](const TypeExpr &type, const auto &self) -> void {
            if (type.kind == TypeExpr::Kind::Named) {
                const auto target = types_.find(type.name);
                if (target != types_.end()
                    && target->second.declaration->kind == TypeDecl::Kind::Interface) {
                    edges.push_back(type.name);
                }
            }
            for (const auto &argument : type.arguments)
                self(argument, self);
        };
        for (const auto &constraint : declaration.parameter_constraints) {
            if (constraint.has_value())
                add_references(*constraint, add_references);
        }
        for (const auto &embedded : declaration.embedded_interfaces) {
            add_references(embedded, add_references);
        }
    }

    std::unordered_map<std::string, std::size_t> index;
    std::unordered_map<std::string, std::size_t> lowlink;
    std::unordered_set<std::string> on_stack;
    std::vector<std::string> stack;
    std::size_t next_index = 0;
    const auto visit = [&](const std::string &name, const auto &self) -> void {
        index[name] = next_index;
        lowlink[name] = next_index++;
        stack.push_back(name);
        on_stack.insert(name);
        for (const auto &target : graph[name]) {
            if (!index.contains(target)) {
                self(target, self);
                lowlink[name] = std::min(lowlink[name], lowlink[target]);
            } else if (on_stack.contains(target)) {
                lowlink[name] = std::min(lowlink[name], index[target]);
            }
        }
        if (lowlink[name] != index[name])
            return;

        std::vector<std::string> component;
        while (!stack.empty()) {
            auto member = std::move(stack.back());
            stack.pop_back();
            on_stack.erase(member);
            component.push_back(member);
            if (member == name)
                break;
        }
        std::unordered_set<std::string> members(component.begin(), component.end());
        bool cyclic = component.size() > 1;
        bool has_requirement = false;
        bool has_external_constraint = false;
        for (const auto &member : component) {
            const auto &declaration = *types_.at(member).declaration;
            has_requirement = has_requirement || !declaration.interface_methods.empty();
            for (const auto &target : graph[member]) {
                cyclic = cyclic || target == member;
                has_external_constraint = has_external_constraint || !members.contains(target);
            }
        }
        if (cyclic && !has_requirement && !has_external_constraint) {
            const auto &declaration = *types_.at(component.front()).declaration;
            report(types_.at(component.front()).file_index,
                "interface constraint cycle has no method requirements", declaration.span);
        }
    };
    for (const auto &[name, edges] : graph) {
        static_cast<void>(edges);
        if (!index.contains(name))
            visit(name, visit);
    }
}

void SemanticAnalyzer::visit_type_declaration(const std::string &name, std::unordered_map<std::string, int> &colors, std::unordered_set<std::string> &reported)
{
    auto &color = colors[name];
    if (color == 1) {
        if (reported.insert(name).second) {
            const auto found = types_.find(name);
            report(found == types_.end() ? current_file_ : found->second.file_index,
                "recursive type definition involving `" + name + "`");
        }
        return;
    }
    if (color == 2) {
        return;
    }
    color = 1;
    const auto found = types_.find(name);
    if (found != types_.end()) {
        const auto &declaration = *found->second.declaration;
        const auto visit = [&](const TypeExpr &type, const auto &self) -> void {
            if (type.kind == TypeExpr::Kind::Pointer || type.kind == TypeExpr::Kind::Borrow
                || type.kind == TypeExpr::Kind::MutableBorrow || type.kind == TypeExpr::Kind::Unit) {
                return;
            }
            if (type.kind == TypeExpr::Kind::Named) {
                const auto target = types_.find(type.name);
                if (target != types_.end()) {
                    visit_type_declaration(type.name, colors, reported);
                }
            }
            for (const auto &argument : type.arguments) {
                self(argument, self);
            }
        };
        if (declaration.underlying.has_value()) {
            visit(*declaration.underlying, visit);
        }
        for (const auto &field : declaration.fields) {
            visit(field.type, visit);
        }
        for (const auto &variant : declaration.variants) {
            if (variant.payload.has_value()) {
                visit(*variant.payload, visit);
            }
        }
    }
    color = 2;
}

void SemanticAnalyzer::validate_type_decl(const TypeDecl &type, std::size_t file_index)
{
    std::unordered_set<std::string> names;
    std::unordered_set<std::string> parameters(type.parameters.begin(), type.parameters.end());
    if (parameters.size() != type.parameters.size()) {
        report(file_index, "duplicate type parameter");
    }
    if (type.kind == TypeDecl::Kind::Struct) {
        for (const auto &field : type.fields) {
            if (!names.insert(field.name).second) {
                report(file_index, "duplicate structure field `" + field.name + "`");
            }
            validate_type(field.type, file_index, type.parameters);
        }
        validate_copy_marker(type, file_index);
    }
    if (type.kind == TypeDecl::Kind::Enum) {
        for (const auto &variant : type.variants) {
            if (!names.insert(variant.name).second) {
                report(file_index, "duplicate enum variant `" + variant.name + "`");
            }
            if (variant.payload.has_value()) {
                validate_type(*variant.payload, file_index, type.parameters);
            }
        }
        validate_copy_marker(type, file_index);
    }
    if (type.underlying.has_value()) {
        validate_type(*type.underlying, file_index, type.parameters);
        if (type.kind == TypeDecl::Kind::NewType)
            validate_copy_marker(type, file_index);
    }
    for (const auto &constraint : type.parameter_constraints) {
        if (constraint.has_value())
            validate_type(*constraint, file_index, type.parameters, true);
    }
    if (type.kind == TypeDecl::Kind::Interface) {
        std::unordered_set<std::string> methods;
        for (const auto &method : type.interface_methods) {
            if (!methods.insert(method.name).second)
                report(file_index, "duplicate interface method `" + method.name + "`", method.span);
            for (const auto &parameter : method.parameters)
                validate_type(parameter.type, file_index, type.parameters);
            if (method.return_type.has_value())
                validate_type(*method.return_type, file_index, type.parameters);
        }
        for (const auto &embedded : type.embedded_interfaces)
            validate_type(embedded, file_index, type.parameters, true);
    }
}

void SemanticAnalyzer::validate_copy_marker(const TypeDecl &type, std::size_t file_index)
{
    const auto found = methods_.find(type.name + ".Copy");
    if (found == methods_.end())
        return;
    const auto &function = *found->second.declaration;
    const bool valid_signature = function.receiver.has_value()
        && function.receiver->type.kind == TypeExpr::Kind::Named
        && receiver_base_name(function.receiver->type) == type.name
        && function.parameters.empty() && !function.return_type.has_value()
        && function.body.empty();
    if (!valid_signature) {
        report(file_index, "`Copy` marker must have signature `func (T) Copy() {}`",
            function.span);
        return;
    }
    if (methods_.contains(type.name + ".Drop")) {
        report(file_index, "a type cannot implement both `Copy` and `Drop`", type.span);
        return;
    }
    copy_markers_.insert(&type);
    std::vector<std::string> copy_parameters;
    for (std::size_t index = 0; index < type.parameter_constraints.size(); ++index) {
        const auto &constraint = type.parameter_constraints[index];
        if (constraint.has_value() && declaration_for(*constraint) == copy_interface_
            && index < type.parameters.size()) {
            copy_parameters.push_back(type.parameters[index]);
        }
    }
    if (type.kind == TypeDecl::Kind::Struct) {
        for (const auto &field : type.fields) {
            if (!is_copy_type(field.type, copy_parameters)) {
                report(file_index, "Copy requires every field to have a Copy type", field.span);
            }
        }
    } else if (type.kind == TypeDecl::Kind::Enum) {
        for (const auto &variant : type.variants) {
            if (variant.payload.has_value()
                && !is_copy_type(*variant.payload, copy_parameters)) {
                report(file_index, "Copy requires every variant payload to have a Copy type",
                    variant.span);
            }
        }
    } else if (type.kind == TypeDecl::Kind::NewType && type.underlying.has_value()
        && !is_copy_type(*type.underlying, copy_parameters)) {
        report(file_index, "Copy requires the underlying type to have a Copy type", type.span);
    }
}

void SemanticAnalyzer::validate_func_decl(const FuncDecl &function, std::size_t file_index)
{
    std::unordered_set<std::string> names;
    const auto generic_parameters = function.type_parameters;
    for (std::size_t index = 0; index < function.type_parameter_constraints.size(); ++index) {
        if (function.type_parameter_constraints[index].has_value()) {
            validate_type(*function.type_parameter_constraints[index], file_index, generic_parameters, true);
        }
    }
    if (function.receiver.has_value()) {
        names.insert(function.receiver->name);
        validate_type(function.receiver->type, file_index, generic_parameters);
    }
    for (const auto &parameter : function.parameters) {
        if (!names.insert(parameter.name).second) {
            report(file_index, "duplicate function parameter `" + parameter.name + "`");
        }
        validate_type(parameter.type, file_index, generic_parameters);
    }
    if (function.return_type.has_value()) {
        validate_type(*function.return_type, file_index, generic_parameters);
    }
    if (function.receiver.has_value()) {
        const auto receiver = function.receiver->type;
        if (receiver.kind == TypeExpr::Kind::Pointer || receiver.kind == TypeExpr::Kind::Unit) {
            report(file_index, "method receiver must be a value or Borrow type");
        }
        const auto found = types_.find(receiver_base_name(receiver));
        if (found != types_.end()) {
            if (found->second.declaration->kind == TypeDecl::Kind::Alias) {
                report(file_index, "a type alias cannot be a method receiver");
            }
            if ((receiver.kind == TypeExpr::Kind::Borrow
                    || receiver.kind == TypeExpr::Kind::MutableBorrow)
                && representation_kind(*found->second.declaration) != TypeDecl::Kind::Struct) {
                report(file_index, "Borrow method receiver requires a structure type");
            }
            if (function.name != "Drop"
                && representation_has_field(*found->second.declaration, function.name)) {
                report(file_index, "method name conflicts with a structure field");
            }
        }
        if (function.name == "Drop"
            && (receiver.kind != TypeExpr::Kind::MutableBorrow
                || !function.parameters.empty() || function.return_type.has_value())) {
            report(file_index, "`Drop` has the fixed signature `(&mut T) Drop()`");
        }
    }
    if (function.name == "main"
        && (function.receiver.has_value() || !function.parameters.empty()
            || function.return_type.has_value())) {
        report(file_index, "`main` must have no receiver, parameters, or return type");
    }
}

void SemanticAnalyzer::validate_type(const TypeExpr &type, std::size_t file_index, const std::vector<std::string> &parameters, bool constraint_position)
{
    if (type.kind == TypeExpr::Kind::Unit) {
        return;
    }
    if (type.kind == TypeExpr::Kind::Never) {
        report(file_index, "`Never` is not a source-level type");
        return;
    }
    const bool is_parameter = std::find(parameters.begin(), parameters.end(), type.name)
        != parameters.end();
    const auto declaration = types_.find(type.name);
    if (!is_parameter && declaration == types_.end()) {
        report(file_index, "unknown type `" + type.name + "`");
    }
    if (declaration != types_.end() && declaration->second.declaration->kind == TypeDecl::Kind::Interface
        && !constraint_position) {
        report(file_index, "interface name may only be used in a constraint or embedding");
    }
    if (declaration != types_.end() && declaration->second.declaration->is_private
        && declaration->second.file_index != file_index) {
        report(file_index, "private type cannot be referenced from another file");
    }
    if (type.kind == TypeExpr::Kind::Named && !type.arguments.empty()) {
        const auto count = type_parameter_counts_.find(type.name);
        if (count == type_parameter_counts_.end()) {
            report(file_index, "type `" + type.name + "` is not parameterized");
        } else if (count->second != type.arguments.size()) {
            report(file_index, "wrong number of type arguments for `" + type.name + "`");
        } else if (const auto type_decl = types_.find(type.name); type_decl != types_.end()) {
            for (std::size_t constraint_index = 0; constraint_index < type_decl->second.declaration->parameter_constraints.size(); ++constraint_index) {
                const auto &constraint = type_decl->second.declaration->parameter_constraints[constraint_index];
                if (!constraint.has_value() || constraint_index >= type.arguments.size())
                    continue;
                if (std::find(parameters.begin(), parameters.end(), type.arguments[constraint_index].name)
                    != parameters.end()) {
                    continue;
                }
                auto substituted = substitute(*constraint, type_decl->second.declaration->parameters,
                    type.arguments);
                std::unordered_set<std::string> active;
                if (!satisfies_interface(type.arguments[constraint_index], substituted, active)) {
                    report(file_index, "type argument for `" + type_decl->second.declaration->parameters[constraint_index] + "` does not satisfy its interface constraint", type.arguments[constraint_index].span);
                }
            }
        }
    }
    for (const auto &argument : type.arguments) {
        validate_type(argument, file_index, parameters, constraint_position);
    }
}

[[nodiscard]] bool SemanticAnalyzer::contains_borrow(const TypeExpr &type) const
{
    std::unordered_set<std::string> seen;
    return contains_borrow(type, seen);
}

[[nodiscard]] bool SemanticAnalyzer::contains_borrow(const TypeExpr &type, std::unordered_set<std::string> &seen) const
{
    if (type.kind == TypeExpr::Kind::Borrow || type.kind == TypeExpr::Kind::MutableBorrow) {
        return true;
    }
    if (type.kind == TypeExpr::Kind::Named) {
        const auto found = types_.find(type.name);
        if (found != types_.end() && found->second.declaration->kind == TypeDecl::Kind::Alias
            && found->second.declaration->underlying.has_value()) {
            if (!seen.insert(type.name).second) {
                return false;
            }
            return contains_borrow(*found->second.declaration->underlying, seen);
        }
    }
    return std::ranges::any_of(type.arguments,
        [&](const auto &argument) { return contains_borrow(argument, seen); });
}

[[nodiscard]] const TypeDecl &SemanticAnalyzer::representation_decl(const TypeDecl &type) const
{
    std::unordered_set<const TypeDecl *> seen;
    const auto *current = &type;
    while ((current->kind == TypeDecl::Kind::Alias || current->kind == TypeDecl::Kind::NewType)
        && current->underlying.has_value()
        && current->underlying->kind == TypeExpr::Kind::Named) {
        if (!seen.insert(current).second) {
            break;
        }
        const auto found = types_.find(current->underlying->name);
        if (found == types_.end() || found->second.declaration == current) {
            break;
        }
        current = found->second.declaration;
    }
    return *current;
}

[[nodiscard]] TypeDecl::Kind SemanticAnalyzer::representation_kind(const TypeDecl &type) const
{
    return representation_decl(type).kind;
}

[[nodiscard]] bool SemanticAnalyzer::representation_has_field(const TypeDecl &type, std::string_view field_name) const
{
    const auto &representation = representation_decl(type);
    return std::any_of(representation.fields.begin(), representation.fields.end(),
        [&](const auto &field) { return field.name == field_name; });
}

void SemanticAnalyzer::validate_function_bodies()
{
    for (std::size_t file_index = 0; file_index < files_.size(); ++file_index) {
        for (const auto &top : files_[file_index].declarations) {
            if (const auto *function = std::get_if<FuncDecl>(&top.value)) {
                check_function(*function, file_index);
            }
        }
    }
}

void SemanticAnalyzer::check_function(const FuncDecl &function, std::size_t file_index)
{
    current_file_ = file_index;
    current_function_ = &function;
    loop_depth_ = 0;
    scopes_.clear();
    scopes_.emplace_back();
    if (function.receiver.has_value()) {
        add_local(function.receiver->name, function.receiver->type);
    }
    for (const auto &parameter : function.parameters) {
        add_local(parameter.name, parameter.type);
    }
    check_block(function.body, false);
    if (function.return_type.has_value() && block_can_fall_through(function.body)) {
        report(current_file_, "function may exit without returning a value");
    }
    scopes_.clear();
    current_function_ = nullptr;
}

void SemanticAnalyzer::check_block(const std::vector<StmtPtr> &statements, bool create_scope)
{
    if (create_scope) {
        scopes_.emplace_back();
    }
    for (const auto &statement : statements) {
        check_statement(*statement);
    }
    if (create_scope) {
        scopes_.pop_back();
    }
}

void SemanticAnalyzer::check_statement(const Stmt &statement)
{
    SpanScope span_scope { active_span_, active_span_ };
    active_span_ = statement.span;
    switch (statement.kind) {
    case Stmt::Kind::Local: {
        const auto actual = infer_expression(*statement.expression,
            statement.declared_type.has_value() ? &*statement.declared_type : nullptr);
        if (statement.declared_type.has_value()) {
            const auto &expected = *statement.declared_type;
            if (!actual.has_value() || (!same_type(*actual, expected)
                    && !can_reborrow_shared(*actual, expected, *statement.expression))) {
                report(current_file_, "local initializer type does not match");
            }
            add_local(statement.name, expected);
        } else if (actual.has_value()) {
            add_local(statement.name, *actual);
        }
        break;
    }
    case Stmt::Kind::Assignment: {
        const auto left = infer_expression(*statement.expression);
        if (!is_location(*statement.expression)) {
            report(current_file_, "assignment target is not a location");
        }
        const auto right = left.has_value()
            ? infer_expression(*statement.second_expression, &*left)
            : infer_expression(*statement.second_expression);
        if (left.has_value() && right.has_value() && !same_type(*left, *right)
            && !can_reborrow_shared(*right, *left, *statement.second_expression)) {
            report(current_file_, "assignment types do not match");
        }
        break;
    }
    case Stmt::Kind::Expression:
        infer_expression(*statement.expression);
        break;
    case Stmt::Kind::If:
        if (statement.pattern.has_value()) {
            check_if_case(statement);
        } else {
            check_condition(*statement.expression);
            check_block(statement.body, true);
        }
        check_block(statement.else_body, true);
        break;
    case Stmt::Kind::While:
        check_condition(*statement.expression);
        ++loop_depth_;
        check_block(statement.body, true);
        --loop_depth_;
        break;
    case Stmt::Kind::Switch:
        check_switch(statement);
        break;
    case Stmt::Kind::Break:
    case Stmt::Kind::Continue:
        if (loop_depth_ == 0) {
            report(current_file_, "loop control statement is outside a `while`");
        }
        break;
    case Stmt::Kind::Return:
        check_return(statement);
        break;
    }
}

[[nodiscard]] bool SemanticAnalyzer::block_can_fall_through(const std::vector<StmtPtr> &statements) const
{
    bool falls_through = true;
    for (const auto &statement : statements) {
        if (!falls_through) {
            break;
        }
        falls_through = statement_can_fall_through(*statement);
    }
    return falls_through;
}

[[nodiscard]] bool SemanticAnalyzer::statement_can_fall_through(const Stmt &statement) const
{
    switch (statement.kind) {
    case Stmt::Kind::Return:
    case Stmt::Kind::Break:
    case Stmt::Kind::Continue:
        return false;
    case Stmt::Kind::If:
        return statement.else_body.empty() || block_can_fall_through(statement.body)
            || block_can_fall_through(statement.else_body);
    case Stmt::Kind::Switch:
        if (statement.cases.empty()) {
            return true;
        }
        for (const auto &clause : statement.cases) {
            if (block_can_fall_through(clause.body)) {
                return true;
            }
        }
        return false;
    case Stmt::Kind::While:
    case Stmt::Kind::Local:
    case Stmt::Kind::Assignment:
    case Stmt::Kind::Expression:
        if (statement.expression != nullptr) {
            const auto found = expression_types_.find(statement.expression.get());
            if (found != expression_types_.end()
                && found->second.kind == TypeExpr::Kind::Never) {
                return false;
            }
        }
        if (statement.second_expression != nullptr) {
            const auto found = expression_types_.find(statement.second_expression.get());
            if (found != expression_types_.end()
                && found->second.kind == TypeExpr::Kind::Never) {
                return false;
            }
        }
        return true;
    }
    return true;
}

void SemanticAnalyzer::add_local(const std::string &name, const TypeExpr &type)
{
    if (!scopes_.back().emplace(name, type).second) {
        report(current_file_, "duplicate local name `" + name + "`");
    }
}

void SemanticAnalyzer::check_condition(const Expr &expression)
{
    const auto type = infer_expression(expression);
    if (type.has_value() && type->kind != TypeExpr::Kind::Never
        && !is_scalar_value(*type, types_.at("bool").declaration)) {
        report(current_file_, "condition must have type `bool`");
    }
}

void SemanticAnalyzer::check_if_case(const Stmt &statement)
{
    const auto inspected = infer_expression(*statement.expression);
    if (!inspected.has_value())
        return;
    const auto *enum_type = find_enum(*inspected);
    if (enum_type == nullptr) {
        report(current_file_, "if case expression must have an enum type");
        return;
    }

    const auto &pattern = *statement.pattern;
    auto info = check_enum_pattern(pattern, *inspected, *enum_type, "if case");
    if (!info.has_value())
        return;
    scopes_.emplace_back();
    if (info->binding.has_value())
        add_local(*info->binding, *info->payload_type);
    check_block(statement.body, false);
    scopes_.pop_back();
}

std::optional<SemanticAnalyzer::EnumPatternInfo> SemanticAnalyzer::check_enum_pattern(
    const EnumPattern &pattern, const TypeExpr &inspected, const TypeDecl &enum_type,
    std::string_view context)
{
    const auto &matched_type = pattern.enum_type;
    if (is_local_name(matched_type.name)
        || find_enum(matched_type) != &enum_type
        || (!matched_type.arguments.empty()
            && !same_type(resolve_alias(matched_type), inspected))) {
        report(current_file_, std::string(context) + " enum type does not match the matched value",
            matched_type.span);
        return std::nullopt;
    }
    const auto *variant = find_variant(enum_type, pattern.variant);
    if (variant == nullptr || !variant_is_visible(*variant, enum_type)) {
        report(current_file_, "unknown " + std::string(context) + " variant `" + pattern.variant + "`",
            pattern.variant_span);
        return std::nullopt;
    }
    if (variant->payload.has_value()
        ? (!pattern.binding.has_value() && !pattern.discard)
        : (pattern.binding.has_value() || pattern.discard)) {
        report(current_file_, variant->payload.has_value()
                ? std::string(context) + " must bind or discard its payload"
                : std::string(context) + " has no payload to bind or discard",
            pattern.span);
        return std::nullopt;
    }
    EnumPatternInfo result { variant, pattern.binding, pattern.discard, std::nullopt };
    if (variant->payload.has_value())
        result.payload_type = substitute_payload(inspected, *variant->payload);
    return result;
}

void SemanticAnalyzer::check_return(const Stmt &statement)
{
    const auto expected = current_function_->return_type.value_or(unit_type());
    if (!statement.expression) {
        if (!same_type(expected, unit_type())) {
            report(current_file_, "return expression is required");
        }
        return;
    }
    const auto actual = infer_expression(*statement.expression, &expected);
    if (actual.has_value() && actual->kind != TypeExpr::Kind::Never
        && !same_type(*actual, expected)) {
        report(current_file_, "return type does not match function result");
    }
}

void SemanticAnalyzer::check_switch(const Stmt &statement)
{
    const auto inspected = infer_expression(*statement.expression);
    if (!inspected.has_value()) {
        return;
    }
    const auto *enum_type = find_enum(*inspected);
    if (enum_type == nullptr) {
        report(current_file_, "switch expression must have an enum type");
        return;
    }
    std::unordered_set<std::string> seen;
    for (const auto &clause : statement.cases) {
        const auto info = check_enum_pattern(clause.pattern, *inspected, *enum_type, "switch case");
        if (!info.has_value())
            continue;
        if (!seen.insert(info->variant->name).second) {
            report(current_file_, "duplicate switch case `" + info->variant->name + "`");
            continue;
        }
        scopes_.emplace_back();
        if (info->binding.has_value())
            add_local(*info->binding, *info->payload_type);
        check_block(clause.body, false);
        scopes_.pop_back();
    }
    if (seen.size() != enum_type->variants.size()) {
        report(current_file_, "switch must cover every enum variant exactly once");
    }
}

std::optional<TypeExpr> SemanticAnalyzer::infer_expression(const Expr &expression, const TypeExpr *expected)
{
    SpanScope span_scope { active_span_, active_span_ };
    active_span_ = expression.span;
    std::optional<TypeExpr> result;
    switch (expression.kind) {
    case Expr::Kind::Integer:
        result = builtin_type(default_integer_type_, default_integer_type_->name);
        break;
    case Expr::Kind::String:
        result = builtin_type(string_type_, string_type_->name);
        break;
    case Expr::Kind::Boolean:
        result = builtin_type(bool_type_, bool_type_->name);
        break;
    case Expr::Kind::Unit:
        result = unit_type();
        break;
    case Expr::Kind::Name:
        result = infer_name(expression.value);
        break;
    case Expr::Kind::Selector:
        result = infer_selector(expression, expected);
        break;
    case Expr::Kind::StructLiteral:
        result = infer_struct_literal(expression);
        break;
    case Expr::Kind::Unary:
        result = infer_unary(expression);
        break;
    case Expr::Kind::Binary:
        result = infer_binary(expression);
        break;
    case Expr::Kind::Call:
        result = infer_call(expression, expected);
        break;
    }
    if (result.has_value()) {
        const bool logical = expression.kind == Expr::Kind::Binary
            && (expression.value == "&&" || expression.value == "||")
            && expression.children.size() == 2;
        bool has_never_child = false;
        for (std::size_t index = 0; index < expression.children.size(); ++index) {
            const auto found = expression_types_.find(expression.children[index].get());
            if (found != expression_types_.end()
                && found->second.kind == TypeExpr::Kind::Never
                && (!logical || index == 0)) {
                has_never_child = true;
                break;
            }
        }
        if (has_never_child) {
            result = never_type();
        }
    }
    if (result.has_value()) {
        expression_types_.insert_or_assign(&expression, *result);
    }
    return result;
}

std::optional<TypeExpr> SemanticAnalyzer::infer_name(const std::string &name)
{
    for (auto scope = scopes_.rbegin(); scope != scopes_.rend(); ++scope) {
        const auto found = scope->find(name);
        if (found != scope->end()) {
            return found->second;
        }
    }
    report(current_file_, "unknown value `" + name + "`");
    return std::nullopt;
}

bool SemanticAnalyzer::is_local_name(const std::string &name) const
{
    return std::ranges::any_of(scopes_, [&](const auto &scope) {
        return scope.contains(name);
    });
}

[[nodiscard]] bool SemanticAnalyzer::is_location(const Expr &expression) const
{
    return expression.kind == Expr::Kind::Name
        || (expression.kind == Expr::Kind::Selector
            && !enum_variant_expressions_.contains(&expression))
        || (expression.kind == Expr::Kind::Unary && expression.value == "*");
}

[[nodiscard]] bool SemanticAnalyzer::is_conversion_name(const std::string &name) const
{
    const auto found = types_.find(name);
    if (found == types_.end()) {
        return false;
    }
    const auto kind = found->second.declaration->kind;
    return kind == TypeDecl::Kind::Alias || kind == TypeDecl::Kind::NewType;
}

[[nodiscard]] const TypeDecl *SemanticAnalyzer::declaration_for(const TypeExpr &type) const
{
    if (type.kind != TypeExpr::Kind::Named)
        return nullptr;
    if (type.declaration != nullptr)
        return type.declaration;
    const auto found = types_.find(type.name);
    return found == types_.end() ? nullptr : found->second.declaration;
}

[[nodiscard]] const TypeDecl *SemanticAnalyzer::scalar_family(const TypeExpr &type) const
{
    const auto *declaration = declaration_for(resolve_alias(type));
    if (declaration == nullptr)
        return nullptr;
    return scalar_types_.contains(declaration) ? declaration : nullptr;
}

[[nodiscard]] bool SemanticAnalyzer::is_scalar_value(const TypeExpr &type,
    const TypeDecl *kind) const
{
    return scalar_family(type) == kind;
}

[[nodiscard]] bool SemanticAnalyzer::is_copy_type(const TypeExpr &type,
    const std::vector<std::string> &copy_parameters) const
{
    switch (type.kind) {
    case TypeExpr::Kind::Unit:
    case TypeExpr::Kind::Never:
    case TypeExpr::Kind::Pointer:
    case TypeExpr::Kind::Borrow:
        return true;
    case TypeExpr::Kind::MutableBorrow:
        return false;
    case TypeExpr::Kind::Named:
        break;
    }
    const auto *declaration = declaration_for(type);
    if (declaration != nullptr && copy_markers_.contains(declaration)) {
        return true;
    }
    if (std::find(copy_parameters.begin(), copy_parameters.end(), type.name)
        != copy_parameters.end())
        return true;
    const auto found = types_.find(type.name);
    if (found == types_.end()) {
        return false;
    }
    const auto &definition = *found->second.declaration;
    if (definition.kind == TypeDecl::Kind::Alias
        && definition.underlying.has_value()) {
        return is_copy_type(*definition.underlying, copy_parameters);
    }
    if (!copy_markers_.contains(&definition))
        return false;
    if (definition.kind == TypeDecl::Kind::NewType) {
        return definition.underlying.has_value()
            && is_copy_type(*definition.underlying, copy_parameters);
    }
    if (definition.kind == TypeDecl::Kind::Struct) {
        return std::all_of(definition.fields.begin(), definition.fields.end(),
            [&](const FieldDecl &field) { return is_copy_type(field.type, copy_parameters); });
    }
    if (definition.kind == TypeDecl::Kind::Enum) {
        return std::all_of(definition.variants.begin(), definition.variants.end(),
            [&](const VariantDecl &variant) {
                return !variant.payload.has_value()
                    || is_copy_type(substitute_payload(type, *variant.payload), copy_parameters);
            });
    }
    return false;
}

[[nodiscard]] bool SemanticAnalyzer::method_satisfies(const TypeExpr &type,
    const InterfaceMethod &method, const TypeExpr &interface_type,
    std::unordered_set<std::string> &active) const
{
    static_cast<void>(interface_type);
    static_cast<void>(active);
    const auto found = methods_.find(receiver_base_name(type) + "." + method.name);
    if (found == methods_.end())
        return false;
    const auto &candidate = *found->second.declaration;
    const auto receiver = candidate.receiver->type;
    bool receiver_ok = false;
    if (type.kind == TypeExpr::Kind::Named) {
        receiver_ok = receiver.kind == TypeExpr::Kind::Named
            || (receiver.kind == TypeExpr::Kind::Borrow && true);
    } else if (type.kind == TypeExpr::Kind::Borrow) {
        receiver_ok = receiver.kind == TypeExpr::Kind::Borrow
            || (receiver.kind == TypeExpr::Kind::Named && is_copy_type(type));
    } else if (type.kind == TypeExpr::Kind::MutableBorrow) {
        receiver_ok = receiver.kind == TypeExpr::Kind::Borrow
            || receiver.kind == TypeExpr::Kind::MutableBorrow
            || (receiver.kind == TypeExpr::Kind::Named && is_copy_type(type));
    }
    if (!receiver_ok || candidate.parameters.size() != method.parameters.size())
        return false;
    for (std::size_t index = 0; index < method.parameters.size(); ++index) {
        if (candidate.parameters[index].variadic != method.parameters[index].variadic
            || !same_type(candidate.parameters[index].type, method.parameters[index].type))
            return false;
    }
    const auto candidate_return = candidate.return_type.value_or(unit_type());
    const auto method_return = method.return_type.value_or(unit_type());
    return same_type(candidate_return, method_return);
}

[[nodiscard]] bool SemanticAnalyzer::satisfies_interface(const TypeExpr &type,
    const TypeExpr &constraint, std::unordered_set<std::string> &active) const
{
    if (constraint.kind != TypeExpr::Kind::Named)
        return false;
    if (declaration_for(constraint) == copy_interface_) {
        return is_copy_type(type);
    }
    const auto found = types_.find(constraint.name);
    if (found == types_.end() || found->second.declaration->kind != TypeDecl::Kind::Interface) {
        return false;
    }
    const auto key = type_key(type) + ":" + type_key(constraint);
    if (!active.insert(key).second)
        return true;
    const auto &declaration = *found->second.declaration;
    if (constraint.arguments.size() != declaration.parameters.size())
        return false;
    for (std::size_t index = 0; index < declaration.parameters.size(); ++index) {
        const auto &parameter_constraint = declaration.parameter_constraints[index];
        if (parameter_constraint.has_value()) {
            auto substituted = substitute(*parameter_constraint, declaration.parameters,
                constraint.arguments);
            if (!satisfies_interface(constraint.arguments[index], substituted, active))
                return false;
        }
    }
    for (const auto &method : declaration.interface_methods) {
        InterfaceMethod substituted = method;
        for (auto &parameter : substituted.parameters) {
            parameter.type = substitute(parameter.type, declaration.parameters, constraint.arguments);
        }
        if (substituted.return_type.has_value()) {
            substituted.return_type = substitute(*substituted.return_type, declaration.parameters,
                constraint.arguments);
        }
        if (!method_satisfies(type, substituted, constraint, active))
            return false;
    }
    for (const auto &embedded : declaration.embedded_interfaces) {
        auto substituted = substitute(embedded, declaration.parameters, constraint.arguments);
        if (!satisfies_interface(type, substituted, active))
            return false;
    }
    return true;
}

[[nodiscard]] std::size_t SemanticAnalyzer::type_decl_file(const TypeDecl &declaration) const
{
    for (const auto &[name, reference] : types_) {
        static_cast<void>(name);
        if (reference.declaration == &declaration) {
            return reference.file_index;
        }
    }
    return current_file_;
}

[[nodiscard]] bool SemanticAnalyzer::variant_is_visible(const VariantDecl &variant, const TypeDecl &enum_declaration) const
{
    return !variant.is_private || type_decl_file(enum_declaration) == current_file_;
}

std::optional<TypeExpr> SemanticAnalyzer::infer_selector(const Expr &expression,
    const TypeExpr *expected)
{
    if (expression.children.size() != 1) {
        report(current_file_, "invalid selector expression");
        return std::nullopt;
    }
    const auto &base = *expression.children.front();
    if (base.kind == Expr::Kind::Name && !is_local_name(base.value)
        && types_.contains(base.value)
        && find_enum(named_type(base.value)) != nullptr) {
        const auto type_ref = types_.find(base.value);
        if (type_ref != types_.end() && type_ref->second.declaration->is_private
            && type_ref->second.file_index != current_file_) {
            report(current_file_, "private type cannot be referenced from another file");
            return std::nullopt;
        }
        const auto *enum_type = find_enum(named_type(base.value));
        const auto *variant = enum_type == nullptr
            ? nullptr
            : find_variant(*enum_type, expression.value);
        if (enum_type != nullptr && variant != nullptr
            && variant_is_visible(*variant, *enum_type)) {
            enum_variant_expressions_.insert(&expression);
            if (variant->payload.has_value()) {
                report(current_file_, "variant constructor requires one payload",
                    expression.span);
                return std::nullopt;
            }
            const auto qualified_type = resolve_alias(
                named_type_with_arguments(base.value, base.type_arguments));
            return check_variant_call({ enum_type, variant },
                qualified_type.arguments, { }, expected);
        }
        report(current_file_, "unknown qualified variant");
        return std::nullopt;
    }
    return infer_field(expression);
}

std::optional<TypeExpr> SemanticAnalyzer::infer_struct_literal(const Expr &expression)
{
    const auto type_ref = types_.find(expression.value);
    if (type_ref == types_.end()
        || representation_kind(*type_ref->second.declaration) != TypeDecl::Kind::Struct) {
        report(current_file_, "structure type not found: `" + expression.value + "`", expression.span);
        return std::nullopt;
    }
    const auto &fields = representation_decl(*type_ref->second.declaration).fields;
    if (type_ref->second.declaration->is_private && type_ref->second.file_index != current_file_) {
        report(current_file_, "private type cannot be constructed from another file", expression.span);
        return std::nullopt;
    }
    std::unordered_set<std::string> seen;
    if (expression.names.size() != expression.children.size()) {
        report(current_file_, "invalid structure literal", expression.span);
        return std::nullopt;
    }
    for (std::size_t index = 0; index < expression.names.size(); ++index) {
        const auto &name = expression.names[index];
        if (!seen.insert(name).second) {
            report(current_file_, "duplicate structure field `" + name + "`", expression.span);
            continue;
        }
        const auto field = std::find_if(fields.begin(), fields.end(), [&](const auto &item) {
            return item.name == name;
        });
        if (field == fields.end()) {
            report(current_file_, "unknown structure field `" + name + "`", expression.span);
            continue;
        }
        if (field->is_private && type_decl_file(*type_ref->second.declaration) != current_file_) {
            report(current_file_, "private field cannot be initialized from another file", expression.span);
            continue;
        }
        const auto actual = infer_expression(*expression.children[index], &field->type);
        if (actual.has_value() && !same_type(*actual, field->type)) {
            report(current_file_, "structure field type does not match", expression.children[index]->span);
        }
    }
    if (seen.size() != fields.size()) {
        report(current_file_, "structure literal must initialize every field", expression.span);
    }
    return builtin_type(type_ref->second.declaration, expression.value);
}

std::optional<TypeExpr> SemanticAnalyzer::infer_unary(const Expr &expression)
{
    const auto child = infer_expression(*expression.children.front());
    if (!child.has_value()) {
        return std::nullopt;
    }
    if (child->kind == TypeExpr::Kind::Never) {
        return never_type();
    }
    if (expression.value == "-") {
        if (!is_scalar_value(*child, default_integer_type_)) {
            report(current_file_, "unary `-` requires `int`");
        }
        return builtin_type(default_integer_type_, default_integer_type_->name);
    }
    if (expression.value == "!") {
        if (!is_scalar_value(*child, bool_type_)) {
            report(current_file_, "unary `!` requires `bool`");
        }
        return builtin_type(bool_type_, bool_type_->name);
    }
    if (expression.value == "&" || expression.value == "&mut") {
        if (!is_location(*expression.children.front()) || child->kind != TypeExpr::Kind::Named) {
            report(current_file_, "borrow requires a named-type location");
        }
        const auto borrow_kind = expression.value == "&mut"
            ? TypeExpr::Kind::MutableBorrow
            : TypeExpr::Kind::Borrow;
        auto borrow = *child;
        borrow.kind = borrow_kind;
        return borrow;
    }
    if (expression.value == "*") {
        if (child->kind != TypeExpr::Kind::Pointer) {
            report(current_file_, "dereference requires a raw pointer");
            return std::nullopt;
        }
        auto result = *child;
        result.kind = TypeExpr::Kind::Named;
        return result;
    }
    report(current_file_, "unknown unary operator");
    return std::nullopt;
}

std::optional<TypeExpr> SemanticAnalyzer::infer_binary(const Expr &expression)
{
    const auto left = infer_expression(*expression.children[0]);
    const auto right = infer_expression(*expression.children[1]);
    if (!left.has_value() || !right.has_value()) {
        return std::nullopt;
    }
    if (expression.value == "&&" || expression.value == "||") {
        if ((left->kind != TypeExpr::Kind::Never && !is_scalar_value(*left, bool_type_))
            || (right->kind != TypeExpr::Kind::Never
                && !is_scalar_value(*right, bool_type_))) {
            report(current_file_, "logical operators require `bool` operands");
        }
        return builtin_type(bool_type_, bool_type_->name);
    }
    if (expression.value == "+" || expression.value == "-" || expression.value == "*") {
        if ((left->kind != TypeExpr::Kind::Never && !is_scalar_value(*left, default_integer_type_))
            || (right->kind != TypeExpr::Kind::Never
                && !is_scalar_value(*right, default_integer_type_))) {
            report(current_file_, "arithmetic operators require `int` operands");
        }
        return builtin_type(default_integer_type_, default_integer_type_->name);
    }
    if (expression.value == "==" || expression.value == "!=") {
        if (!same_type(*left, *right)) {
            report(current_file_, "equality operands must have the same type");
        }
        return builtin_type(bool_type_, bool_type_->name);
    }
    if (expression.value == "<" || expression.value == "<=" || expression.value == ">"
        || expression.value == ">=") {
        if ((left->kind != TypeExpr::Kind::Never && !is_scalar_value(*left, default_integer_type_))
            || (right->kind != TypeExpr::Kind::Never
                && !is_scalar_value(*right, default_integer_type_))) {
            report(current_file_, "ordering operators require `int` operands");
        }
        return builtin_type(bool_type_, bool_type_->name);
    }
    report(current_file_, "unknown binary operator");
    return std::nullopt;
}

std::optional<TypeExpr> SemanticAnalyzer::infer_call(const Expr &expression, const TypeExpr *expected)
{
    if (expression.children.empty()) {
        report(current_file_, "invalid call expression");
        return std::nullopt;
    }
    const auto &callee = *expression.children.front();
    std::vector<const Expr *> arguments;
    for (std::size_t index = 1; index < expression.children.size(); ++index) {
        arguments.push_back(expression.children[index].get());
    }

    if (callee.kind == Expr::Kind::Name) {
        for (auto scope = scopes_.rbegin(); scope != scopes_.rend(); ++scope) {
            if (scope->contains(callee.value)) {
                report(current_file_, "value `" + callee.value + "` is not callable");
                for (const auto *argument : arguments)
                    infer_expression(*argument);
                return std::nullopt;
            }
        }
    }

    // A built-in operation participates only when no source declaration
    // occupies the same name in the source namespace.
    if (callee.kind == Expr::Kind::Name) {
        const auto function = functions_.find(callee.value);
        if (function != functions_.end()) {
            if (function->second.declaration->is_private
                && function->second.file_index != current_file_) {
                report(current_file_, "private function cannot be called from another file");
                return std::nullopt;
            }
            auto type_arguments = callee.type_arguments;
            if (type_arguments.empty() && !function->second.declaration->type_parameters.empty()) {
                type_arguments.resize(function->second.declaration->type_parameters.size());
                for (std::size_t index = 0; index < std::min(arguments.size(), function->second.declaration->parameters.size()); ++index) {
                    const auto actual = infer_expression(*arguments[index]);
                    if (actual.has_value()) {
                        auto pattern = function->second.declaration->parameters[index].type;
                        if ((pattern.kind == TypeExpr::Kind::Borrow
                                || pattern.kind == TypeExpr::Kind::MutableBorrow)
                            && actual->kind != pattern.kind) {
                            pattern.kind = TypeExpr::Kind::Named;
                        }
                        auto inferred_actual = *actual;
                        if (pattern.kind == TypeExpr::Kind::Named
                            && (inferred_actual.kind == TypeExpr::Kind::Borrow
                                || inferred_actual.kind == TypeExpr::Kind::MutableBorrow))
                            inferred_actual.kind = TypeExpr::Kind::Named;
                        infer_type_arguments(pattern, inferred_actual,
                            function->second.declaration->type_parameters, type_arguments);
                    }
                }
                if (std::ranges::any_of(type_arguments, [](const auto &type) { return type.name.empty(); })) {
                    report(current_file_, "cannot infer function type arguments");
                    type_arguments.clear();
                }
            }
            const auto result = check_function_call(*function->second.declaration,
                arguments, type_arguments);
            if (type_arguments.size() == function->second.declaration->type_parameters.size()) {
                expression_type_arguments_[&expression] = type_arguments;
            }
            return result;
        }
    }

    if (callee.kind == Expr::Kind::Name && callee.type_arguments.empty()
        && (callee.value == "panic" || callee.value == "drop"
            || callee.value == "new" || callee.value == "print"
            || callee.value == "addr")) {
        if (callee.value == "panic") {
            if (!check_argument_count(arguments, 0)) {
                for (const auto argument : arguments)
                    infer_expression(*argument);
            }
            return never_type();
        }
        if (!check_argument_count(arguments, 1)) {
            for (const auto argument : arguments)
                infer_expression(*argument);
            return std::nullopt;
        }
        if (callee.value == "new") {
            const auto &value = *arguments.front();
            if (value.kind != Expr::Kind::StructLiteral) {
                report(current_file_, "`new` requires a structure literal");
                infer_expression(value);
                return std::nullopt;
            }
            const auto result = infer_expression(value);
            return result;
        }
        const auto argument = infer_expression(*arguments.front());
        if (!argument.has_value())
            return std::nullopt;
        if (argument->kind == TypeExpr::Kind::Never)
            return never_type();
        if (callee.value == "addr") {
            if (!is_location(*arguments.front()) || argument->kind != TypeExpr::Kind::Named
                || find_structure(*argument) == nullptr) {
                report(current_file_, "addr requires a structure location");
            }
            auto pointer = *argument;
            pointer.kind = TypeExpr::Kind::Pointer;
            return pointer;
        }
        if (callee.value == "print") {
            return unit_type();
        }
        if (callee.value == "drop") {
            if (!is_location(*arguments.front()))
                report(current_file_, "`drop` requires a location");
            else if (is_copy_type(*argument))
                report(current_file_, "cannot drop a Copy value");
            return unit_type();
        }
        report(current_file_, "unknown built-in function");
        return std::nullopt;
    }

    if (callee.kind == Expr::Kind::Name && is_conversion_name(callee.value)) {
        if (arguments.size() != 1) {
            report(current_file_, "scalar conversion requires one argument");
        } else {
            const auto actual = infer_expression(*arguments.front());
            const auto target = builtin_type(types_.at(callee.value).declaration,
                callee.value);
            if (actual.has_value() && actual->kind != TypeExpr::Kind::Never
                && (!is_copy_type(*actual)
                    || scalar_family(*actual) != scalar_family(target))) {
                report(current_file_, "scalar conversion requires a Copy value in the same family");
            }
        }
        return builtin_type(types_.at(callee.value).declaration, callee.value);
    }
    if (callee.kind == Expr::Kind::Selector) {
        const auto &base = *callee.children.front();
        if (base.kind == Expr::Kind::Name && !is_local_name(base.value)
            && types_.contains(base.value)
            && find_enum(named_type(base.value)) != nullptr) {
            const auto type_ref = types_.find(base.value);
            if (type_ref != types_.end() && type_ref->second.declaration->is_private
                && type_ref->second.file_index != current_file_) {
                report(current_file_, "private type cannot be referenced from another file");
                return std::nullopt;
            }
            const auto type = named_type_with_arguments(base.value, base.type_arguments);
            const auto *enum_type = find_enum(type);
            if (enum_type != nullptr) {
                const auto *variant = find_variant(*enum_type, callee.value);
                if (variant != nullptr && variant_is_visible(*variant, *enum_type)) {
                    if (!variant->payload.has_value()) {
                        report(current_file_, "payloadless variant is a value and cannot be called",
                            callee.span);
                        return std::nullopt;
                    }
                    const auto qualified_type = resolve_alias(
                        named_type_with_arguments(base.value, base.type_arguments));
                    return check_variant_call({ enum_type, variant },
                        qualified_type.arguments, arguments, expected);
                }
            }
        }
    }
    if (callee.kind == Expr::Kind::Selector && !callee.children.empty()) {
        const auto receiver = infer_expression(*callee.children.front());
        if (receiver.has_value()) {
            const auto key = receiver_base_name(*receiver) + "." + callee.value;
            const auto method = methods_.find(key);
            if (method != methods_.end()) {
                if (method->second.declaration->is_private
                    && method->second.file_index != current_file_) {
                    report(current_file_, "private method cannot be called from another file");
                    return std::nullopt;
                }
                if (callee.value == "Drop") {
                    report(current_file_, "`Drop` cannot be called directly");
                    return std::nullopt;
                }
                if (callee.value == "Copy") {
                    report(current_file_, "`Copy` is a compile-time marker and cannot be called");
                    return std::nullopt;
                }
                return check_method_call(*method->second.declaration, *receiver, arguments);
            }
        }
    }
    report(current_file_, "unknown function, method, or variant constructor");
    return std::nullopt;
}

std::optional<TypeExpr> SemanticAnalyzer::infer_field(const Expr &expression)
{
    const auto base = infer_expression(*expression.children.front());
    if (!base.has_value()) {
        return std::nullopt;
    }
    if (base->kind == TypeExpr::Kind::Never) {
        return never_type();
    }
    const auto *structure = find_structure(*base);
    if (structure == nullptr) {
        report(current_file_, "field access requires a structure value");
        return std::nullopt;
    }
    const auto field = std::find_if(structure->fields.begin(), structure->fields.end(),
        [&](const auto &item) { return item.name == expression.value; });
    if (field == structure->fields.end()) {
        report(current_file_, "unknown structure field `" + expression.value + "`");
        return std::nullopt;
    }
    if (field->is_private && type_decl_file(*structure) != current_file_) {
        report(current_file_, "private field cannot be accessed from another file");
        return std::nullopt;
    }
    if (base->kind == TypeExpr::Kind::Pointer && !is_copy_type(field->type)) {
        report(current_file_, "raw-pointer field access requires a Copy field");
        return std::nullopt;
    }
    return field->type;
}

std::optional<TypeExpr> SemanticAnalyzer::check_function_call(const FuncDecl &function, const std::vector<const Expr *> &arguments,
    const std::vector<TypeExpr> &type_arguments)
{
    if (type_arguments.size() != function.type_parameters.size()) {
        if (!function.type_parameters.empty())
            report(current_file_, "wrong number of function type arguments");
    }
    if (type_arguments.size() == function.type_parameters.size()) {
        for (std::size_t index = 0; index < function.type_parameter_constraints.size(); ++index) {
            if (!function.type_parameter_constraints[index].has_value())
                continue;
            auto constraint = substitute(*function.type_parameter_constraints[index],
                function.type_parameters, type_arguments);
            std::unordered_set<std::string> active;
            if (!satisfies_interface(type_arguments[index], constraint, active)) {
                report(current_file_, "function type argument does not satisfy its interface constraint",
                    type_arguments[index].span);
            }
        }
    }
    std::vector<TypeExpr> parameter_types;
    parameter_types.reserve(function.parameters.size());
    for (const auto &parameter : function.parameters) {
        parameter_types.push_back(substitute(parameter.type, function.type_parameters, type_arguments));
    }
    check_argument_count(arguments, function.parameters.size());
    const auto count = std::min(arguments.size(), parameter_types.size());
    for (std::size_t index = 0; index < count; ++index) {
        const auto &parameter = parameter_types[index];
        const auto actual = infer_expression(*arguments[index]);
        if (!actual.has_value())
            continue;
        const bool borrow_parameter = parameter.kind == TypeExpr::Kind::Borrow
            || parameter.kind == TypeExpr::Kind::MutableBorrow;
        bool matches = same_type(*actual, parameter);
        if (borrow_parameter && !matches) {
            auto referent = parameter;
            referent.kind = TypeExpr::Kind::Named;
            matches = same_type(*actual, referent)
                && is_location(*arguments[index]);
        }
        if (!matches)
            matches = can_reborrow_shared(*actual, parameter, *arguments[index]);
        if (!matches) {
            report(current_file_, "function argument type does not match");
        }
    }
    for (std::size_t index = count; index < arguments.size(); ++index) {
        infer_expression(*arguments[index]);
    }
    return function.return_type.has_value()
        ? substitute(*function.return_type, function.type_parameters, type_arguments)
        : unit_type();
}

bool SemanticAnalyzer::check_argument_count(const std::vector<const Expr *> &arguments, std::size_t expected)
{
    if (arguments.size() == expected)
        return true;
    report(current_file_, "wrong number of arguments");
    return false;
}

std::optional<TypeExpr> SemanticAnalyzer::check_method_call(const FuncDecl &function, const TypeExpr &receiver, const std::vector<const Expr *> &arguments)
{
    if (function.receiver.has_value() && !same_receiver(function.receiver->type, receiver)) {
        report(current_file_, "method receiver type does not match");
    }
    return check_function_call(function, arguments);
}

std::optional<TypeExpr> SemanticAnalyzer::check_variant_call(const VariantRef &reference, const std::vector<TypeExpr> &type_arguments, const std::vector<const Expr *> &arguments, const TypeExpr *expected)
{
    const auto &variant = *reference.variant;
    const auto &declaration = *reference.enum_declaration;
    std::vector<TypeExpr> resolved_arguments = type_arguments;
    const auto normalized_expected = expected == nullptr ? TypeExpr { } : resolve_alias(*expected);
    if (resolved_arguments.empty() && expected != nullptr
        && normalized_expected.kind == TypeExpr::Kind::Named
        && normalized_expected.name == declaration.name
        && normalized_expected.arguments.size() == declaration.parameters.size()) {
        resolved_arguments = normalized_expected.arguments;
    }
    if (resolved_arguments.empty() && !declaration.parameters.empty()
        && variant.payload.has_value() && arguments.size() == 1) {
        const auto actual = infer_expression(*arguments.front());
        if (actual.has_value()) {
            resolved_arguments.resize(declaration.parameters.size());
            if (!infer_type_arguments(*variant.payload, *actual, declaration.parameters,
                    resolved_arguments)) {
                resolved_arguments.clear();
            }
        }
    }
    if (resolved_arguments.size() != declaration.parameters.size()
        || std::ranges::any_of(resolved_arguments,
            [](const TypeExpr &argument) { return argument.name.empty(); })) {
        if (!declaration.parameters.empty()) {
            report(current_file_, "cannot infer enum type arguments");
            return std::nullopt;
        }
    }
    for (std::size_t constraint_index = 0; constraint_index < declaration.parameter_constraints.size(); ++constraint_index) {
        const auto &constraint = declaration.parameter_constraints[constraint_index];
        if (!constraint.has_value() || constraint->name != "Copy")
            continue;
        const auto &parameter = declaration.parameters[constraint_index];
        const auto position = std::find(declaration.parameters.begin(),
            declaration.parameters.end(), parameter);
        if (position != declaration.parameters.end()) {
            const auto index = static_cast<std::size_t>(position - declaration.parameters.begin());
            if (index < resolved_arguments.size() && !is_copy_type(resolved_arguments[index])) {
                report(current_file_, "type argument for `" + parameter + "` does not satisfy the Copy constraint");
            }
        }
    }
    auto enum_type = named_type_with_arguments(declaration.name, resolved_arguments);
    if (variant.payload.has_value()) {
        if (arguments.size() != 1) {
            report(current_file_, "variant constructor requires one payload");
        } else {
            const auto payload_type = substitute_payload(enum_type, *variant.payload);
            const auto actual = infer_expression(*arguments.front(), &payload_type);
            if (actual.has_value() && !same_type(*actual, payload_type)) {
                report(current_file_, "variant payload type does not match");
            }
        }
    } else if (!arguments.empty()) {
        report(current_file_, "variant constructor does not accept a payload");
    }
    return enum_type;
}

bool SemanticAnalyzer::same_receiver(const TypeExpr &receiver, const TypeExpr &value)
{
    if (receiver_base_name(receiver) != receiver_base_name(value)) {
        return false;
    }
    if (receiver.kind == TypeExpr::Kind::Named) {
        return value.kind == TypeExpr::Kind::Named;
    }
    if (receiver.kind == TypeExpr::Kind::Borrow) {
        return value.kind == TypeExpr::Kind::Named || value.kind == TypeExpr::Kind::Borrow
            || value.kind == TypeExpr::Kind::MutableBorrow;
    }
    if (receiver.kind == TypeExpr::Kind::MutableBorrow) {
        return value.kind == TypeExpr::Kind::Named
            || value.kind == TypeExpr::Kind::MutableBorrow;
    }
    return false;
}

[[nodiscard]] const TypeDecl *SemanticAnalyzer::find_structure(const TypeExpr &type) const
{
    const auto found = types_.find(receiver_base_name(type));
    if (found == types_.end()
        || representation_kind(*found->second.declaration) != TypeDecl::Kind::Struct) {
        return nullptr;
    }
    return &representation_decl(*found->second.declaration);
}

[[nodiscard]] const TypeDecl *SemanticAnalyzer::find_enum(const TypeExpr &type) const
{
    const auto normalized = resolve_alias(type);
    if (normalized.kind != TypeExpr::Kind::Named) {
        return nullptr;
    }
    const auto found = types_.find(normalized.name);
    if (found == types_.end()
        || representation_kind(*found->second.declaration) != TypeDecl::Kind::Enum) {
        return nullptr;
    }
    return &representation_decl(*found->second.declaration);
}

[[nodiscard]] const VariantDecl *SemanticAnalyzer::find_variant(const TypeDecl &enum_type, std::string_view name) const
{
    const auto found = std::find_if(enum_type.variants.begin(), enum_type.variants.end(),
        [&](const auto &variant) { return variant.name == name; });
    return found == enum_type.variants.end() ? nullptr : &*found;
}

[[nodiscard]] TypeExpr SemanticAnalyzer::named_type_with_arguments(const std::string &name, const std::vector<TypeExpr> &arguments) const
{
    const auto found = types_.find(name);
    TypeExpr type = found == types_.end() ? named_type(name)
                                          : builtin_type(found->second.declaration, name);
    type.arguments = arguments;
    return type;
}

[[nodiscard]] TypeExpr SemanticAnalyzer::substitute_payload(const TypeExpr &enum_type, const TypeExpr &payload) const
{
    const auto normalized = resolve_alias(enum_type);
    const auto found = types_.find(receiver_base_name(normalized));
    if (found == types_.end()) {
        return payload;
    }
    const auto &declaration = representation_decl(*found->second.declaration);
    const auto &parameters = declaration.parameters;
    if (normalized.arguments.size() != parameters.size()) {
        return payload;
    }
    return substitute(payload, parameters, normalized.arguments);
}

bool SemanticAnalyzer::infer_type_arguments(const TypeExpr &pattern, const TypeExpr &actual, const std::vector<std::string> &parameters, std::vector<TypeExpr> &arguments) const
{
    if (pattern.kind != TypeExpr::Kind::Named && pattern.kind == actual.kind
        && pattern.arguments.empty()) {
        const auto parameter = std::find(parameters.begin(), parameters.end(), pattern.name);
        if (parameter != parameters.end()) {
            const auto index = static_cast<std::size_t>(parameter - parameters.begin());
            TypeExpr pointee = actual;
            pointee.kind = TypeExpr::Kind::Named;
            if (arguments[index].name.empty()) {
                arguments[index] = std::move(pointee);
                return true;
            }
            return same_type(arguments[index], pointee);
        }
    }
    if (pattern.kind == TypeExpr::Kind::Named) {
        const auto parameter = std::find(parameters.begin(), parameters.end(), pattern.name);
        if (parameter != parameters.end() && pattern.arguments.empty()) {
            const auto index = static_cast<std::size_t>(parameter - parameters.begin());
            if (arguments[index].name.empty()) {
                arguments[index] = actual;
                return true;
            }
            return same_type(arguments[index], actual);
        }
    }
    if (pattern.kind != actual.kind || pattern.name != actual.name
        || pattern.arguments.size() != actual.arguments.size()) {
        return false;
    }
    for (std::size_t index = 0; index < pattern.arguments.size(); ++index) {
        if (!infer_type_arguments(pattern.arguments[index], actual.arguments[index], parameters,
                arguments)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] TypeExpr SemanticAnalyzer::substitute(const TypeExpr &type, const std::vector<std::string> &parameters, const std::vector<TypeExpr> &arguments) const
{
    if (type.kind == TypeExpr::Kind::Named) {
        const auto parameter = std::find(parameters.begin(), parameters.end(), type.name);
        if (parameter != parameters.end()) {
            return arguments[static_cast<std::size_t>(parameter - parameters.begin())];
        }
    }
    TypeExpr result = type;
    if (type.kind != TypeExpr::Kind::Named && type.arguments.empty()) {
        const auto parameter = std::find(parameters.begin(), parameters.end(), type.name);
        if (parameter != parameters.end()) {
            const auto index = static_cast<std::size_t>(parameter - parameters.begin());
            if (index < arguments.size()) {
                result.name = arguments[index].name;
                result.arguments = arguments[index].arguments;
            }
        }
    }
    for (auto &argument : result.arguments) {
        argument = substitute(argument, parameters, arguments);
    }
    return result;
}

[[nodiscard]] TypeExpr SemanticAnalyzer::resolve_alias(const TypeExpr &type) const
{
    TypeExpr current = type;
    std::unordered_set<const TypeDecl *> seen;
    while (current.kind == TypeExpr::Kind::Named) {
        const auto *declaration = declaration_for(current);
        if (declaration == nullptr || !seen.insert(declaration).second) {
            break;
        }
        if (declaration->kind != TypeDecl::Kind::Alias
            || !declaration->underlying.has_value()) {
            break;
        }
        if (current.arguments.size() != declaration->parameters.size())
            break;
        current = substitute(*declaration->underlying, declaration->parameters,
            current.arguments);
    }
    return current;
}

[[nodiscard]] bool SemanticAnalyzer::can_reborrow_shared(const TypeExpr &source,
    const TypeExpr &target, const Expr &expression) const
{
    if (source.kind != TypeExpr::Kind::MutableBorrow
        || target.kind != TypeExpr::Kind::Borrow || !is_location(expression))
        return false;
    auto shared = source;
    shared.kind = TypeExpr::Kind::Borrow;
    return same_type(shared, target);
}

[[nodiscard]] bool SemanticAnalyzer::same_type(const TypeExpr &left, const TypeExpr &right) const
{
    if (left.kind == TypeExpr::Kind::Never || right.kind == TypeExpr::Kind::Never) {
        return true;
    }
    const auto compare = [&](const TypeExpr &a, const TypeExpr &b,
                             const auto &self) -> bool {
        if (a.kind != b.kind || a.arguments.size() != b.arguments.size())
            return false;
        if (a.kind == TypeExpr::Kind::Named) {
            const auto *a_declaration = declaration_for(a);
            const auto *b_declaration = declaration_for(b);
            if (a_declaration != nullptr || b_declaration != nullptr) {
                if (a_declaration != b_declaration)
                    return false;
            } else if (a.name != b.name) {
                return false;
            }
        } else if (a.name != b.name) {
            return false;
        }
        for (std::size_t index = 0; index < a.arguments.size(); ++index) {
            if (!self(a.arguments[index], b.arguments[index], self))
                return false;
        }
        return true;
    };
    return compare(resolve_alias(left), resolve_alias(right), compare);
}

[[nodiscard]] std::string SemanticAnalyzer::type_key(const TypeExpr &type)
{
    std::string key;
    switch (type.kind) {
    case TypeExpr::Kind::Unit:
        return "()";
    case TypeExpr::Kind::Never:
        return "!";
    case TypeExpr::Kind::Named:
        key = type.name;
        break;
    case TypeExpr::Kind::Pointer:
        key = "*" + type.name;
        break;
    case TypeExpr::Kind::Borrow:
        key = "&" + type.name;
        break;
    case TypeExpr::Kind::MutableBorrow:
        key = "&mut " + type.name;
        break;
    }
    if (!type.arguments.empty()) {
        key += '[';
        for (const auto &argument : type.arguments) {
            key += type_key(argument) + ",";
        }
        key += ']';
    }
    return key;
}

} // namespace ryo::compiler
