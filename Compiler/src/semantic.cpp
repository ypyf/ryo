#include <ryo/compiler/semantic.hpp>

#include <algorithm>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <unordered_map>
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

} // namespace

SemanticAnalyzer::SemanticAnalyzer(const std::vector<SourceFile> &files)
    : files_(files)
{
    for (const auto name : { "int", "bool", "string", "u8" }) {
        TypeDecl scalar;
        scalar.kind = TypeDecl::Kind::NewType;
        scalar.name = name;
        core_types_.push_back(std::move(scalar));
    }

    TypeDecl vec;
    vec.kind = TypeDecl::Kind::Struct;
    vec.name = "Vec";
    vec.parameters.push_back("T");
    core_types_.push_back(std::move(vec));

    TypeDecl result;
    result.kind = TypeDecl::Kind::Enum;
    result.name = "Result";
    result.parameters = { "T", "E" };
    result.parameter_constraints.resize(2);
    result.variants.push_back({ false, "Ok", named_type("T"), { } });
    result.variants.push_back({ false, "Err", named_type("E"), { } });
    core_types_.push_back(std::move(result));

    for (const auto &type : core_types_) {
        types_.emplace(type.name, TypeRef { &type, 0 });
        type_parameter_counts_.emplace(type.name, type.parameters.size());
    }
}

SemanticResult SemanticAnalyzer::analyze() {
        collect_declarations();
        validate_type_cycles();
        validate_declarations();
        validate_function_bodies();
        if (main_count_ == 0) {
            report(0, "compilation unit must define exactly one `main` function");
        } else if (main_count_ > 1) {
            report(main_file_, "compilation unit must define exactly one `main` function");
        }
        std::unordered_map<const Expr *, HIRValueCategory> expression_categories;
        for (const auto &[expression, type] : expression_types_) {
            auto category = HIRValueCategory::Copy;
            const bool enum_variant = enum_variant_expressions_.contains(expression);
            const bool is_heap_allocation = expression->kind == Expr::Kind::Call
                && !expression->children.empty()
                && expression->children.front()->kind == Expr::Kind::Name
                && expression->children.front()->value == "new";
            if (is_heap_allocation) {
                category = HIRValueCategory::Owned;
            } else if ((expression->kind == Expr::Kind::Name
                || (expression->kind == Expr::Kind::Selector && !enum_variant))
                || (expression->kind == Expr::Kind::Unary && expression->value == "*")) {
                category = HIRValueCategory::Location;
            } else if (type.kind == TypeExpr::Kind::Never) {
                category = HIRValueCategory::Never;
            } else if (type.kind == TypeExpr::Kind::Borrow) {
                category = HIRValueCategory::SharedBorrow;
            } else if (type.kind == TypeExpr::Kind::MutableBorrow) {
                category = HIRValueCategory::MutableBorrow;
            } else if (!is_copy_type(type)) {
                category = HIRValueCategory::Owned;
            }
            expression_categories.emplace(expression, category);
        }
        auto typed = make_hir_program(files_, expression_types_, expression_categories);
        return SemanticResult { std::move(diagnostics_), std::move(typed) };
    }

void SemanticAnalyzer::report(std::size_t file_index, std::string message, SourceSpan span)
    {
        if (span.end_offset <= span.begin_offset) span = active_span_;
        diagnostics_.push_back({ file_index, span, std::move(message) });
    }

void SemanticAnalyzer::collect_declarations() {
        for (std::size_t file_index = 0; file_index < files_.size(); ++file_index) {
            for (const auto &top : files_[file_index].declarations) {
                if (const auto *type = std::get_if<TypeDecl>(&top.value)) {
                    if (type->name == "Copy" || type->name == "panic"
                        || type->name == "int" || type->name == "bool"
                        || type->name == "string" || type->name == "u8" || type->name == "Vec"
                        || type->name == "Result") {
                        report(file_index, "`" + type->name + "` is reserved by the core environment");
                        continue;
                    }
                    if (types_.contains(type->name) || functions_.contains(type->name)) {
                        report(file_index, "duplicate top-level declaration `" + type->name + "`");
                    } else {
                        types_.emplace(type->name, TypeRef { type, file_index });
                        type_parameter_counts_.emplace(type->name, type->parameters.size());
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
                    if (function.name == "print" || function.name == "panic"
                        || types_.contains(function.name)
                        || functions_.contains(function.name)) {
                        report(file_index, "duplicate top-level declaration `" + function.name + "`");
                    } else {
                        functions_.emplace(function.name, FunctionRef { &function, file_index });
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

std::string SemanticAnalyzer::receiver_base_name(const TypeExpr &type) {
        if (type.kind == TypeExpr::Kind::Borrow || type.kind == TypeExpr::Kind::MutableBorrow
            || type.kind == TypeExpr::Kind::Pointer || type.kind == TypeExpr::Kind::Named) {
            return type.name;
        }
        return { };
    }

void SemanticAnalyzer::validate_declarations() {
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

void SemanticAnalyzer::validate_type_cycles() {
        std::unordered_map<std::string, int> colors;
        std::unordered_set<std::string> reported;
        for (const auto &[name, reference] : types_) {
            static_cast<void>(reference);
            visit_type_declaration(name, colors, reported);
        }
    }

void SemanticAnalyzer::visit_type_declaration(const std::string &name, std::unordered_map<std::string, int> &colors, std::unordered_set<std::string> &reported) {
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

void SemanticAnalyzer::validate_type_decl(const TypeDecl &type, std::size_t file_index) {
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
            if (type.kind == TypeDecl::Kind::NewType) validate_copy_marker(type, file_index);
        }
        for (const auto &constraint : type.parameter_constraints) {
            if (constraint.has_value()) validate_type(*constraint, file_index, type.parameters, true);
        }
        if (type.kind == TypeDecl::Kind::Interface) {
            std::unordered_set<std::string> methods;
            for (const auto &method : type.interface_methods) {
                if (!methods.insert(method.name).second) report(file_index, "duplicate interface method `" + method.name + "`", method.span);
                for (const auto &parameter : method.parameters) validate_type(parameter.type, file_index, type.parameters);
                if (method.return_type.has_value()) validate_type(*method.return_type, file_index, type.parameters);
            }
            for (const auto &embedded : type.embedded_interfaces) validate_type(embedded, file_index, type.parameters, true);
        }
    }

void SemanticAnalyzer::validate_copy_marker(const TypeDecl &type, std::size_t file_index)
{
    const auto found = methods_.find(type.name + ".Copy");
    if (found == methods_.end()) return;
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
    copy_markers_.insert(type.name);
    std::vector<std::string> copy_parameters;
    for (std::size_t index = 0; index < type.parameter_constraints.size(); ++index) {
        const auto &constraint = type.parameter_constraints[index];
        if (constraint.has_value() && constraint->kind == TypeExpr::Kind::Named
            && constraint->name == "Copy" && index < type.parameters.size()) {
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

void SemanticAnalyzer::validate_func_decl(const FuncDecl &function, std::size_t file_index) {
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

void SemanticAnalyzer::validate_type(const TypeExpr &type, std::size_t file_index, const std::vector<std::string> &parameters, bool constraint_position) {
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
        if (type.name != "int" && type.name != "bool" && type.name != "u8"
            && type.name != "string" && type.name != "Copy" && type.name != "Vec"
            && !is_parameter && declaration == types_.end()) {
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
                    if (!constraint.has_value() || constraint_index >= type.arguments.size()) continue;
                    auto substituted = substitute(*constraint, type_decl->second.declaration->parameters,
                        type.arguments);
                    std::unordered_set<std::string> active;
                    if (!satisfies_interface(type.arguments[constraint_index], substituted, active)) {
                        report(file_index, "type argument for `"
                            + type_decl->second.declaration->parameters[constraint_index]
                            + "` does not satisfy its interface constraint", type.arguments[constraint_index].span);
                    }
                }
            }
        }
        for (const auto &argument : type.arguments) {
            validate_type(argument, file_index, parameters, constraint_position);
        }
    }

[[nodiscard]] bool SemanticAnalyzer::contains_borrow(const TypeExpr &type) const {
        std::unordered_set<std::string> seen;
        return contains_borrow(type, seen);
    }

[[nodiscard]] bool SemanticAnalyzer::contains_borrow(const TypeExpr &type, std::unordered_set<std::string> &seen) const {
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

[[nodiscard]] const TypeDecl & SemanticAnalyzer::representation_decl(const TypeDecl &type) const {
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

[[nodiscard]] TypeDecl::Kind SemanticAnalyzer::representation_kind(const TypeDecl &type) const {
        return representation_decl(type).kind;
    }

[[nodiscard]] bool SemanticAnalyzer::representation_has_field(const TypeDecl &type, std::string_view field_name) const {
        const auto &representation = representation_decl(type);
        return std::any_of(representation.fields.begin(), representation.fields.end(),
            [&](const auto &field) { return field.name == field_name; });
    }

void SemanticAnalyzer::validate_function_bodies() {
        for (std::size_t file_index = 0; file_index < files_.size(); ++file_index) {
            for (const auto &top : files_[file_index].declarations) {
                if (const auto *function = std::get_if<FuncDecl>(&top.value)) {
                    check_function(*function, file_index);
                }
            }
        }
    }

void SemanticAnalyzer::check_function(const FuncDecl &function, std::size_t file_index) {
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

void SemanticAnalyzer::check_block(const std::vector<StmtPtr> &statements, bool create_scope) {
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

void SemanticAnalyzer::check_statement(const Stmt &statement) {
        SpanScope span_scope { active_span_, active_span_ };
        active_span_ = statement.span;
        switch (statement.kind) {
        case Stmt::Kind::Local: {
            const auto type = infer_expression(*statement.expression);
            if (type.has_value()) {
                add_local(statement.name, *type);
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
            if (left.has_value() && right.has_value() && !same_type(*left, *right)) {
                report(current_file_, "assignment types do not match");
            }
            break;
        }
        case Stmt::Kind::Expression:
            infer_expression(*statement.expression);
            break;
        case Stmt::Kind::If:
            check_condition(*statement.expression);
            check_block(statement.body, true);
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

[[nodiscard]] bool SemanticAnalyzer::block_can_fall_through(const std::vector<StmtPtr> &statements) const {
        bool falls_through = true;
        for (const auto &statement : statements) {
            if (!falls_through) {
                break;
            }
            falls_through = statement_can_fall_through(*statement);
        }
        return falls_through;
    }

[[nodiscard]] bool SemanticAnalyzer::statement_can_fall_through(const Stmt &statement) const {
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

void SemanticAnalyzer::add_local(const std::string &name, const TypeExpr &type) {
        if (!scopes_.back().emplace(name, type).second) {
            report(current_file_, "duplicate local name `" + name + "`");
        }
    }

void SemanticAnalyzer::check_condition(const Expr &expression) {
        const auto type = infer_expression(expression);
        if (type.has_value() && type->kind != TypeExpr::Kind::Never
            && !is_scalar_value(*type, "bool")) {
            report(current_file_, "condition must have type `bool`");
        }
    }

void SemanticAnalyzer::check_return(const Stmt &statement) {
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

void SemanticAnalyzer::check_switch(const Stmt &statement) {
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
            const auto &pattern = *clause.pattern;
            const Expr *selector = &pattern;
            const Expr *binding = nullptr;
            if (pattern.kind == Expr::Kind::Call) {
                if (pattern.children.size() != 2) {
                    report(current_file_, "switch case requires a single binding name", pattern.span);
                    continue;
                }
                selector = pattern.children.front().get();
                binding = pattern.children[1].get();
                if (binding->kind != Expr::Kind::Name || !binding->type_arguments.empty()) {
                    report(current_file_, "switch case requires a binding name", binding->span);
                    continue;
                }
            }
            if (selector->kind != Expr::Kind::Selector
                || selector->children.front()->kind != Expr::Kind::Name) {
                report(current_file_, "switch case requires a qualified enum variant", pattern.span);
                continue;
            }
            const auto &qualifier = *selector->children.front();
            if (is_local_name(qualifier.value)
                || find_enum(named_type(qualifier.value)) != enum_type
                || (!qualifier.type_arguments.empty()
                    && !same_type(resolve_alias(named_type_with_arguments(qualifier.value,
                        qualifier.type_arguments)), *inspected))) {
                report(current_file_, "switch case enum type does not match the switched value",
                    qualifier.span);
                continue;
            }
            if (!seen.insert(selector->value).second) {
                report(current_file_, "duplicate switch case `" + selector->value + "`");
                continue;
            }
            const auto *variant = find_variant(*enum_type, selector->value);
            if (variant == nullptr || !variant_is_visible(*variant, *enum_type)) {
                report(current_file_, "unknown switch variant `" + selector->value + "`");
                continue;
            }
            scopes_.emplace_back();
            if (binding != nullptr) {
                if (!variant->payload.has_value()) {
                    report(current_file_, "switch case has no payload to bind");
                } else {
                    add_local(binding->value, substitute_payload(*inspected, *variant->payload));
                }
            } else if (variant->payload.has_value()) {
                report(current_file_, "switch case must bind its payload");
            }
            check_block(clause.body, false);
            scopes_.pop_back();
        }
        if (seen.size() != enum_type->variants.size()) {
            report(current_file_, "switch must cover every enum variant exactly once");
        }
    }

std::optional<TypeExpr> SemanticAnalyzer::infer_expression(const Expr &expression, const TypeExpr *expected) {
        SpanScope span_scope { active_span_, active_span_ };
        active_span_ = expression.span;
        std::optional<TypeExpr> result;
        switch (expression.kind) {
        case Expr::Kind::Integer:
            result = named_type("int");
            break;
        case Expr::Kind::String:
            result = named_type("string");
            break;
        case Expr::Kind::Boolean:
            result = named_type("bool");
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

std::optional<TypeExpr> SemanticAnalyzer::infer_name(const std::string &name) {
        for (auto scope = scopes_.rbegin(); scope != scopes_.rend(); ++scope) {
            const auto found = scope->find(name);
            if (found != scope->end()) {
                return found->second;
            }
        }
        report(current_file_, "unknown value `" + name + "`");
        return std::nullopt;
    }

bool SemanticAnalyzer::is_local_name(const std::string &name) const {
        return std::ranges::any_of(scopes_, [&](const auto &scope) {
            return scope.contains(name);
        });
    }

[[nodiscard]] bool SemanticAnalyzer::is_location(const Expr &expression) const {
        return expression.kind == Expr::Kind::Name
            || (expression.kind == Expr::Kind::Selector
                && !enum_variant_expressions_.contains(&expression))
            || (expression.kind == Expr::Kind::Unary && expression.value == "*");
    }

[[nodiscard]] bool SemanticAnalyzer::is_conversion_name(const std::string &name) const {
        if (name == "int" || name == "bool" || name == "u8") {
            return true;
        }
        const auto found = types_.find(name);
        if (found == types_.end()) {
            return false;
        }
        return found->second.declaration->kind == TypeDecl::Kind::Alias
            || found->second.declaration->kind == TypeDecl::Kind::NewType;
    }

[[nodiscard]] std::string SemanticAnalyzer::scalar_family(const TypeExpr &type) const {
        const auto normalized = resolve_alias(type);
        if (normalized.kind != TypeExpr::Kind::Named) {
            return { };
        }
        if (normalized.name == "int" || normalized.name == "bool"
            || normalized.name == "u8") {
            return normalized.name;
        }
        const auto found = types_.find(normalized.name);
        if (found != types_.end() && found->second.declaration->kind == TypeDecl::Kind::NewType
            && found->second.declaration->underlying.has_value()) {
            return scalar_family(*found->second.declaration->underlying);
        }
        return { };
    }

[[nodiscard]] bool SemanticAnalyzer::is_scalar_value(const TypeExpr &type, std::string_view name) const {
        return scalar_family(type) == name;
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
        if (type.name == "int" || type.name == "bool" || type.name == "u8"
            || type.name == "string") {
            return true;
        }
        if (std::find(copy_parameters.begin(), copy_parameters.end(), type.name)
            != copy_parameters.end()) return true;
        const auto found = types_.find(type.name);
        if (found == types_.end()) {
            return false;
        }
        const auto &declaration = *found->second.declaration;
        if (declaration.kind == TypeDecl::Kind::Alias
            && declaration.underlying.has_value()) {
            return is_copy_type(*declaration.underlying, copy_parameters);
        }
        if (!copy_markers_.contains(declaration.name)) return false;
        if (declaration.kind == TypeDecl::Kind::NewType) {
            return declaration.underlying.has_value()
                && is_copy_type(*declaration.underlying, copy_parameters);
        }
        if (declaration.kind == TypeDecl::Kind::Struct) {
            return std::all_of(declaration.fields.begin(), declaration.fields.end(),
                [&](const FieldDecl &field) { return is_copy_type(field.type, copy_parameters); });
        }
        if (declaration.kind == TypeDecl::Kind::Enum) {
            return std::all_of(declaration.variants.begin(), declaration.variants.end(),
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
    if (found == methods_.end()) return false;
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
    if (!receiver_ok || candidate.parameters.size() != method.parameters.size()) return false;
    for (std::size_t index = 0; index < method.parameters.size(); ++index) {
        if (candidate.parameters[index].variadic != method.parameters[index].variadic
            || !same_type(candidate.parameters[index].type, method.parameters[index].type)) return false;
    }
    const auto candidate_return = candidate.return_type.value_or(unit_type());
    const auto method_return = method.return_type.value_or(unit_type());
    return same_type(candidate_return, method_return);
}

[[nodiscard]] bool SemanticAnalyzer::satisfies_interface(const TypeExpr &type,
    const TypeExpr &constraint, std::unordered_set<std::string> &active) const
{
    if (constraint.kind != TypeExpr::Kind::Named) return false;
    if (constraint.name == "Copy") return is_copy_type(type);
    const auto found = types_.find(constraint.name);
    if (found == types_.end() || found->second.declaration->kind != TypeDecl::Kind::Interface) {
        return false;
    }
    const auto key = type_key(type) + ":" + type_key(constraint);
    if (!active.insert(key).second) return true;
    const auto &declaration = *found->second.declaration;
    if (constraint.arguments.size() != declaration.parameters.size()) return false;
    for (std::size_t index = 0; index < declaration.parameters.size(); ++index) {
        const auto &parameter_constraint = declaration.parameter_constraints[index];
        if (parameter_constraint.has_value()) {
            auto substituted = substitute(*parameter_constraint, declaration.parameters,
                constraint.arguments);
            if (!satisfies_interface(constraint.arguments[index], substituted, active)) return false;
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
        if (!method_satisfies(type, substituted, constraint, active)) return false;
    }
    for (const auto &embedded : declaration.embedded_interfaces) {
        auto substituted = substitute(embedded, declaration.parameters, constraint.arguments);
        if (!satisfies_interface(type, substituted, active)) return false;
    }
    return true;
}

[[nodiscard]] std::size_t SemanticAnalyzer::type_decl_file(const TypeDecl &declaration) const {
        for (const auto &[name, reference] : types_) {
            static_cast<void>(name);
            if (reference.declaration == &declaration) {
                return reference.file_index;
            }
        }
        return current_file_;
    }

[[nodiscard]] bool SemanticAnalyzer::variant_is_visible(const VariantDecl &variant, const TypeDecl &enum_declaration) const {
        return !variant.is_private || type_decl_file(enum_declaration) == current_file_;
    }

std::optional<TypeExpr> SemanticAnalyzer::infer_selector(const Expr &expression,
    const TypeExpr *expected) {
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

std::optional<TypeExpr> SemanticAnalyzer::infer_struct_literal(const Expr &expression) {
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
        return named_type(expression.value);
    }

std::optional<TypeExpr> SemanticAnalyzer::infer_unary(const Expr &expression) {
        const auto child = infer_expression(*expression.children.front());
        if (!child.has_value()) {
            return std::nullopt;
        }
        if (child->kind == TypeExpr::Kind::Never) {
            return never_type();
        }
        if (expression.value == "-") {
            if (!is_scalar_value(*child, "int")) {
                report(current_file_, "unary `-` requires `int`");
            }
            return named_type("int");
        }
        if (expression.value == "!") {
            if (!is_scalar_value(*child, "bool")) {
                report(current_file_, "unary `!` requires `bool`");
            }
            return named_type("bool");
        }
        if (expression.value == "&" || expression.value == "&mut") {
            if (!is_location(*expression.children.front())) {
                report(current_file_, "Borrow requires a location");
            }
            TypeExpr borrow = *child;
            borrow.kind = expression.value == "&" ? TypeExpr::Kind::Borrow
                                                  : TypeExpr::Kind::MutableBorrow;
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

std::optional<TypeExpr> SemanticAnalyzer::infer_binary(const Expr &expression) {
        const auto left = infer_expression(*expression.children[0]);
        const auto right = infer_expression(*expression.children[1]);
        if (!left.has_value() || !right.has_value()) {
            return std::nullopt;
        }
        if (expression.value == "&&" || expression.value == "||") {
            if ((left->kind != TypeExpr::Kind::Never && !is_scalar_value(*left, "bool"))
                || (right->kind != TypeExpr::Kind::Never
                    && !is_scalar_value(*right, "bool"))) {
                report(current_file_, "logical operators require `bool` operands");
            }
            return named_type("bool");
        }
        if (expression.value == "+" || expression.value == "-" || expression.value == "*") {
            if ((left->kind != TypeExpr::Kind::Never && !is_scalar_value(*left, "int"))
                || (right->kind != TypeExpr::Kind::Never
                    && !is_scalar_value(*right, "int"))) {
                report(current_file_, "arithmetic operators require `int` operands");
            }
            return named_type("int");
        }
        if (expression.value == "==" || expression.value == "!=") {
            if (!same_type(*left, *right)) {
                report(current_file_, "equality operands must have the same type");
            }
            return named_type("bool");
        }
        if (expression.value == "<" || expression.value == "<=" || expression.value == ">"
            || expression.value == ">=") {
            if ((left->kind != TypeExpr::Kind::Never && !is_scalar_value(*left, "int"))
                || (right->kind != TypeExpr::Kind::Never
                    && !is_scalar_value(*right, "int"))) {
                report(current_file_, "ordering operators require `int` operands");
            }
            return named_type("bool");
        }
        report(current_file_, "unknown binary operator");
        return std::nullopt;
    }

std::optional<TypeExpr> SemanticAnalyzer::infer_call(const Expr &expression, const TypeExpr *expected) {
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
                    for (const auto *argument : arguments) infer_expression(*argument);
                    return std::nullopt;
                }
            }
        }

        if (callee.kind == Expr::Kind::Name && callee.type_arguments.empty()
            && (callee.value == "panic" || callee.value == "drop" || callee.value == "addr"
                || callee.value == "new" || callee.value == "print")) {
            if (callee.value == "panic") {
                if (!check_argument_count(arguments, 0)) {
                    for (const auto argument : arguments) infer_expression(*argument);
                }
                return never_type();
            }
            if (!check_argument_count(arguments, 1)) {
                for (const auto argument : arguments) infer_expression(*argument);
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
            if (!argument.has_value()) return std::nullopt;
            if (argument->kind == TypeExpr::Kind::Never) return never_type();
            if (callee.value == "print") {
                return unit_type();
            }
            if (callee.value == "drop") {
                if (!is_location(*arguments.front())) report(current_file_, "`drop` requires a location");
                else if (is_copy_type(*argument)) report(current_file_, "cannot drop a Copy value");
                return unit_type();
            }
            if (!is_location(*arguments.front()) || argument->kind != TypeExpr::Kind::Named
                || find_structure(*argument) == nullptr) {
                report(current_file_, "`addr` requires a structure location");
            }
            auto pointer = *argument;
            pointer.kind = TypeExpr::Kind::Pointer;
            return pointer;
        }

        if (callee.kind == Expr::Kind::Name && is_conversion_name(callee.value)) {
            if (arguments.size() != 1) {
                report(current_file_, "scalar conversion requires one argument");
            } else {
                const auto actual = infer_expression(*arguments.front());
                const auto target = named_type(callee.value);
                if (actual.has_value() && actual->kind != TypeExpr::Kind::Never
                    && (!is_copy_type(*actual)
                        || scalar_family(*actual) != scalar_family(target))) {
                    report(current_file_, "scalar conversion requires a Copy value in the same family");
                }
            }
            return named_type(callee.value);
        }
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
                            infer_type_arguments(function->second.declaration->parameters[index].type,
                                *actual, function->second.declaration->type_parameters, type_arguments);
                        }
                    }
                    if (std::ranges::any_of(type_arguments, [](const auto &type) { return type.name.empty(); })) {
                        report(current_file_, "cannot infer function type arguments");
                        type_arguments.clear();
                    }
                }
                return check_function_call(*function->second.declaration, arguments, type_arguments);
            }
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

std::optional<TypeExpr> SemanticAnalyzer::infer_field(const Expr &expression) {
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
    const std::vector<TypeExpr> &type_arguments) {
        if (type_arguments.size() != function.type_parameters.size()) {
            if (!function.type_parameters.empty()) report(current_file_, "wrong number of function type arguments");
        }
        if (type_arguments.size() == function.type_parameters.size()) {
            for (std::size_t index = 0; index < function.type_parameter_constraints.size(); ++index) {
                if (!function.type_parameter_constraints[index].has_value()) continue;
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
            const auto actual = infer_expression(*arguments[index], &parameter_types[index]);
            if (actual.has_value() && !same_type(*actual, parameter_types[index])) {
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

bool SemanticAnalyzer::check_argument_count(const std::vector<const Expr *> &arguments, std::size_t expected) {
        if (arguments.size() == expected) return true;
        report(current_file_, "wrong number of arguments");
        return false;
    }

std::optional<TypeExpr> SemanticAnalyzer::check_method_call(const FuncDecl &function, const TypeExpr &receiver, const std::vector<const Expr *> &arguments) {
        if (function.receiver.has_value() && !same_receiver(function.receiver->type, receiver)) {
            report(current_file_, "method receiver type does not match");
        }
        return check_function_call(function, arguments);
    }

std::optional<TypeExpr> SemanticAnalyzer::check_variant_call(const VariantRef &reference, const std::vector<TypeExpr> &type_arguments, const std::vector<const Expr *> &arguments, const TypeExpr *expected) {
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
            if (!constraint.has_value() || constraint->name != "Copy") continue;
            const auto &parameter = declaration.parameters[constraint_index];
            const auto position = std::find(declaration.parameters.begin(),
                declaration.parameters.end(), parameter);
            if (position != declaration.parameters.end()) {
                const auto index = static_cast<std::size_t>(position - declaration.parameters.begin());
                if (index < resolved_arguments.size() && !is_copy_type(resolved_arguments[index])) {
                    report(current_file_, "type argument for `" + parameter
                        + "` does not satisfy the Copy constraint");
                }
            }
        }
        const auto enum_type = named_type_with_arguments(declaration.name, resolved_arguments);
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

bool SemanticAnalyzer::same_receiver(const TypeExpr &receiver, const TypeExpr &value) {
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

[[nodiscard]] const TypeDecl * SemanticAnalyzer::find_structure(const TypeExpr &type) const {
        const auto found = types_.find(receiver_base_name(type));
        if (found == types_.end()
            || representation_kind(*found->second.declaration) != TypeDecl::Kind::Struct) {
            return nullptr;
        }
        return &representation_decl(*found->second.declaration);
    }

[[nodiscard]] const TypeDecl * SemanticAnalyzer::find_enum(const TypeExpr &type) const {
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

[[nodiscard]] const VariantDecl * SemanticAnalyzer::find_variant(const TypeDecl &enum_type, std::string_view name) const {
        const auto found = std::find_if(enum_type.variants.begin(), enum_type.variants.end(),
            [&](const auto &variant) { return variant.name == name; });
        return found == enum_type.variants.end() ? nullptr : &*found;
    }

[[nodiscard]] TypeExpr SemanticAnalyzer::named_type_with_arguments(const std::string &name, const std::vector<TypeExpr> &arguments) const {
        TypeExpr type = named_type(name);
        type.arguments = arguments;
        return type;
    }

[[nodiscard]] TypeExpr SemanticAnalyzer::substitute_payload(const TypeExpr &enum_type, const TypeExpr &payload) const {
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

bool SemanticAnalyzer::infer_type_arguments(const TypeExpr &pattern, const TypeExpr &actual, const std::vector<std::string> &parameters, std::vector<TypeExpr> &arguments) const {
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

[[nodiscard]] TypeExpr SemanticAnalyzer::substitute(const TypeExpr &type, const std::vector<std::string> &parameters, const std::vector<TypeExpr> &arguments) const {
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

[[nodiscard]] TypeExpr SemanticAnalyzer::resolve_alias(const TypeExpr &type) const {
        TypeExpr current = type;
        std::unordered_set<std::string> seen;
        while (current.kind == TypeExpr::Kind::Named) {
            if (!seen.insert(current.name).second) {
                break;
            }
            const auto found = types_.find(current.name);
            if (found == types_.end() || found->second.declaration->kind != TypeDecl::Kind::Alias
                || !found->second.declaration->underlying.has_value()) {
                break;
            }
            const auto &alias = *found->second.declaration;
            if (current.arguments.size() != alias.parameters.size()) break;
            current = substitute(*alias.underlying, alias.parameters, current.arguments);
        }
        return current;
    }

[[nodiscard]] bool SemanticAnalyzer::same_type(const TypeExpr &left, const TypeExpr &right) const {
        if (left.kind == TypeExpr::Kind::Never || right.kind == TypeExpr::Kind::Never) {
            return true;
        }
        return type_key(resolve_alias(left)) == type_key(resolve_alias(right));
    }

[[nodiscard]] std::string SemanticAnalyzer::type_key(const TypeExpr &type) {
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
            key += "[";
            for (const auto &argument : type.arguments) {
                key += type_key(argument) + ",";
            }
            key += "]";
        }
        return key;
    }

} // namespace ryo::compiler
