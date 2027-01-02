#include <ryo/compiler/parser.hpp>

#include <algorithm>
#include <utility>

namespace ryo::compiler {

namespace {

template<typename Declaration> void normalize_parameter_pack(Declaration &declaration)
{
    declaration.generic_parameter_packs.resize(declaration.generic_parameters.size(), false);
    if (!declaration.parameters.empty()) {
        auto &parameter = declaration.parameters.back();
        auto &type = parameter.type.terms.front();
        if (parameter.variadic && type.kind == TypeExpr::Kind::Named && type.name == "any"
            && !type.qualifier && type.generic_arguments.empty()) {
            type.name = "$args";
            declaration.generic_parameters.emplace_back(type.name);
            declaration.generic_parameter_packs.push_back(true);
            declaration.parameter_constraints.emplace_back(std::nullopt);
            declaration.parameter_spans.emplace_back(parameter.span);
        } else if (parameter.variadic && type.kind == TypeExpr::Kind::Named && !type.qualifier
            && type.generic_arguments.empty()) {
            const auto named = std::ranges::find(declaration.generic_parameters, type.name);
            if (named != declaration.generic_parameters.end()) {
                const auto index
                    = static_cast<std::size_t>(named - declaration.generic_parameters.begin());
                if (declaration.parameter_constraints[index])
                    declaration.generic_parameter_packs[index] = true;
            }
        }
    }
}

enum class OperatorContext { Unary, Binary, Assignment };

struct OperatorSyntax {
    std::string_view spelling;
    OperatorContext context;
    SyntaxOperator operation;
    int precedence = -1;
};

constexpr OperatorSyntax operators[] {
    { "-", OperatorContext::Unary, SyntaxOperator::Negate },
    { "~", OperatorContext::Unary, SyntaxOperator::BitwiseNot },
    { "!", OperatorContext::Unary, SyntaxOperator::LogicalNot },
    { "&", OperatorContext::Unary, SyntaxOperator::AddressOf },
    { "*", OperatorContext::Unary, SyntaxOperator::Dereference },
    { "||", OperatorContext::Binary, SyntaxOperator::LogicalOr, 1 },
    { "&&", OperatorContext::Binary, SyntaxOperator::LogicalAnd, 2 },
    { "|", OperatorContext::Binary, SyntaxOperator::BitwiseOr, 3 },
    { "^", OperatorContext::Binary, SyntaxOperator::BitwiseXor, 4 },
    { "&", OperatorContext::Binary, SyntaxOperator::BitwiseAnd, 5 },
    { "==", OperatorContext::Binary, SyntaxOperator::Equal, 6 },
    { "!=", OperatorContext::Binary, SyntaxOperator::NotEqual, 6 },
    { "<", OperatorContext::Binary, SyntaxOperator::Less, 7 },
    { "<=", OperatorContext::Binary, SyntaxOperator::LessEqual, 7 },
    { ">", OperatorContext::Binary, SyntaxOperator::Greater, 7 },
    { ">=", OperatorContext::Binary, SyntaxOperator::GreaterEqual, 7 },
    { "is", OperatorContext::Binary, SyntaxOperator::TypeIs, 7 },
    { "<<", OperatorContext::Binary, SyntaxOperator::ShiftLeft, 8 },
    { ">>", OperatorContext::Binary, SyntaxOperator::ShiftRight, 8 },
    { "+", OperatorContext::Binary, SyntaxOperator::Add, 9 },
    { "-", OperatorContext::Binary, SyntaxOperator::Subtract, 9 },
    { "*", OperatorContext::Binary, SyntaxOperator::Multiply, 10 },
    { "/", OperatorContext::Binary, SyntaxOperator::Divide, 10 },
    { "%", OperatorContext::Binary, SyntaxOperator::Remainder, 10 },
    { "=", OperatorContext::Assignment, SyntaxOperator::Assign },
    { "+=", OperatorContext::Assignment, SyntaxOperator::AddAssign },
    { "-=", OperatorContext::Assignment, SyntaxOperator::SubtractAssign },
    { "*=", OperatorContext::Assignment, SyntaxOperator::MultiplyAssign },
    { "/=", OperatorContext::Assignment, SyntaxOperator::DivideAssign },
    { "%=", OperatorContext::Assignment, SyntaxOperator::RemainderAssign },
    { "&=", OperatorContext::Assignment, SyntaxOperator::BitwiseAndAssign },
    { "|=", OperatorContext::Assignment, SyntaxOperator::BitwiseOrAssign },
    { "^=", OperatorContext::Assignment, SyntaxOperator::BitwiseXorAssign },
    { "<<=", OperatorContext::Assignment, SyntaxOperator::ShiftLeftAssign },
    { ">>=", OperatorContext::Assignment, SyntaxOperator::ShiftRightAssign },
};

const OperatorSyntax *find_operator(std::string_view spelling, OperatorContext context)
{
    const auto found = std::ranges::find_if(operators,
        [&](const auto &entry) { return entry.context == context && entry.spelling == spelling; });
    return found == std::end(operators) ? nullptr : found;
}

class Parser {
public:
    explicit Parser(const std::vector<Token> &tokens)
        : tokens_(tokens)
    {
    }

    ParseResult parse()
    {
        auto source = parse_source_file();
        if (source.has_value() && diagnostics_.empty()) {
            return ParseResult { std::move(source), diagnostics_.take() };
        }
        return ParseResult { std::nullopt, diagnostics_.take() };
    }

private:
    const std::vector<Token> &tokens_;
    std::size_t position_ = 0;
    DiagnosticEngine diagnostics_;
    bool parsing_condition_ = false;

    [[nodiscard]] const Token &current() const
    {
        return tokens_[std::min(position_, tokens_.size() - 1)];
    }

    [[nodiscard]] const Token &lookahead(std::size_t offset) const
    {
        return tokens_[std::min(position_ + offset, tokens_.size() - 1)];
    }

    [[nodiscard]] bool at(std::string_view lexeme) const { return current().lexeme == lexeme; }

    [[nodiscard]] bool at(TokenKind kind) const { return current().kind == kind; }

    [[nodiscard]] static std::string token_description(const Token &token)
    {
        if (token.kind == TokenKind::EndOfFile)
            return "end of file";
        if (token.kind == TokenKind::Keyword)
            return "keyword `" + token.lexeme + "`";
        return "`" + token.lexeme + "`";
    }

    [[nodiscard]] bool at_end() const { return at(TokenKind::EndOfFile); }

    [[nodiscard]] SourceSpan span_from(const Token &start) const
    {
        const auto &end
            = position_ == 0 ? start : tokens_[std::min(position_ - 1, tokens_.size() - 1)];
        return { 0, start.begin_offset, end.end_offset };
    }

    [[nodiscard]] bool block_followed_by_pipeline() const
    {
        if (!at("{"))
            return false;
        std::size_t depth = 0;
        for (std::size_t index = position_; index < tokens_.size(); ++index) {
            if (tokens_[index].lexeme == "{") {
                ++depth;
            } else if (tokens_[index].lexeme == "}") {
                --depth;
                if (depth == 0)
                    return index + 1 < tokens_.size() && tokens_[index + 1].lexeme == "|>";
            }
        }
        return false;
    }

    [[nodiscard]] static SourceSpan span_from(const Token &start, const SourceSpan &end)
    {
        return { 0, start.begin_offset, end.end_offset };
    }

    void report(std::string message)
    {
        if (diagnostics_.empty()) {
            diagnostics_.push_back({ DiagnosticPhase::Parser,
                { 0, current().begin_offset, current().end_offset }, std::move(message) });
        }
        position_ = tokens_.size() - 1;
    }

    void report_with_note(std::string message, std::string note, SourceSpan span)
    {
        if (diagnostics_.empty()) {
            DiagnosticRecord diagnostic(DiagnosticPhase::Parser, span, std::move(message));
            DiagnosticRecord explanation(DiagnosticPhase::Parser, span, std::move(note));
            explanation.severity = DiagnosticSeverity::Note;
            diagnostic.notes.push_back(std::move(explanation));
            diagnostics_.push_back(std::move(diagnostic));
        }
        position_ = tokens_.size() - 1;
    }

    bool consume(std::string_view lexeme)
    {
        if (!at(lexeme)) {
            return false;
        }
        ++position_;
        return true;
    }

    bool expect(std::string_view lexeme)
    {
        if (consume(lexeme)) {
            return true;
        }
        report("expected `" + std::string(lexeme) + "`");
        return false;
    }

    [[nodiscard]] static bool is_name_token(const Token &token)
    {
        return token.kind == TokenKind::Identifier || token.kind == TokenKind::Keyword;
    }

    [[nodiscard]] static bool is_value_name_token(const Token &token)
    {
        return token.kind == TokenKind::Identifier;
    }

    [[nodiscard]] static bool is_expression_name_token(const Token &token)
    {
        return is_value_name_token(token) || token.lexeme == "Self" || token.lexeme == "void";
    }

    std::optional<std::string> take_name(bool value_name = false)
    {
        if ((value_name && !is_value_name_token(current()))
            || (!value_name && !is_name_token(current()))) {
            report("expected identifier");
            return std::nullopt;
        }
        auto name = current().lexeme;
        ++position_;
        return name;
    }

    std::optional<SourceFile> parse_source_file()
    {
        SourceFile source;
        while (at("import")) {
            auto import = parse_import_decl();
            if (!import)
                return std::nullopt;
            source.imports.push_back(std::move(*import));
        }

        while (!at_end()) {
            if (at("if")) {
                auto conditional = parse_if_decl();
                if (!conditional)
                    return std::nullopt;
                source.conditional_declarations.push_back(std::move(*conditional));
                continue;
            }
            if (at("compile_error")) {
                auto call = parse_top_level_compile_error();
                if (!call)
                    return std::nullopt;
                source.compile_errors.push_back(std::move(call));
                continue;
            }
            if (!parse_top_decl(source)) {
                return std::nullopt;
            }
        }
        return source;
    }

    ExprPtr parse_top_level_compile_error()
    {
        auto expression = parse_expression();
        if (!expression || !expect(";"))
            return { };
        if (expression->kind != Expr::Kind::Call || expression->children.empty()
            || expression->children.front()->reference().kind != Expr::Kind::Name
            || expression->children.front()->reference().value != "compile_error") {
            report("only a compile_error call is allowed as a top-level expression");
            return { };
        }
        return expression;
    }

    std::optional<ImportDecl> parse_import_decl()
    {
        const auto start = current();
        consume("import");
        ImportDecl import;
        import.span = span_from(start);
        if (consume("{")) {
            import.kind = ImportDecl::Kind::Symbols;
            if (at("}")) {
                report("expected imported name");
                return std::nullopt;
            }
            while (true) {
                const auto item_start = current();
                auto first = take_name(true);
                if (!first)
                    return std::nullopt;
                ImportItem item { { std::move(*first) }, std::nullopt, span_from(item_start) };
                while (consume(".")) {
                    auto member = take_name(true);
                    if (!member)
                        return std::nullopt;
                    item.path.push_back(std::move(*member));
                }
                if (consume("as")) {
                    auto alias = take_name(true);
                    if (!alias)
                        return std::nullopt;
                    item.alias = std::move(*alias);
                }
                import.items.push_back(std::move(item));
                if (!consume(","))
                    break;
                if (at("}"))
                    break;
            }
            if (!expect("}") || !expect("from"))
                return std::nullopt;
        }
        if (!at(TokenKind::String)) {
            report("expected import path string");
            return std::nullopt;
        }
        import.path = current().decoded_string;
        ++position_;
        if (import.kind == ImportDecl::Kind::Module && consume("as")) {
            auto alias = take_name(true);
            if (!alias)
                return std::nullopt;
            import.module_alias = std::move(*alias);
        }
        if (!expect(";"))
            return std::nullopt;
        import.span = span_from(start);
        return import;
    }

    std::optional<IfDecl> parse_if_decl()
    {
        const auto start = current();
        consume("if");
        IfDecl conditional;
        const auto parse_body = [&]() -> std::optional<IfDecl::Branch> {
            if (!expect("{"))
                return std::nullopt;
            SourceFile fragment;
            while (!at("}") && !at_end()) {
                if (at("import")) {
                    auto import = parse_import_decl();
                    if (!import)
                        return std::nullopt;
                    fragment.imports.push_back(std::move(*import));
                } else if (at("if")) {
                    auto nested = parse_if_decl();
                    if (!nested)
                        return std::nullopt;
                    fragment.conditional_declarations.push_back(std::move(*nested));
                } else if (at("compile_error")) {
                    auto call = parse_top_level_compile_error();
                    if (!call)
                        return std::nullopt;
                    fragment.compile_errors.push_back(std::move(call));
                } else if (!parse_top_decl(fragment)) {
                    return std::nullopt;
                }
            }
            if (!expect("}"))
                return std::nullopt;
            IfDecl::Branch branch;
            branch.imports = std::move(fragment.imports);
            branch.declarations = std::move(fragment.declarations);
            branch.tests = std::move(fragment.tests);
            branch.instances = std::move(fragment.instances);
            branch.conditional_declarations = std::move(fragment.conditional_declarations);
            branch.compile_errors = std::move(fragment.compile_errors);
            return branch;
        };
        while (true) {
            auto condition = parse_condition_expression();
            if (!condition)
                return std::nullopt;
            auto branch = parse_body();
            if (!branch)
                return std::nullopt;
            branch->condition = std::move(condition);
            conditional.branches.push_back(std::move(*branch));
            if (!consume("else"))
                break;
            if (consume("if"))
                continue;
            auto fallback = parse_body();
            if (!fallback)
                return std::nullopt;
            conditional.fallback = std::move(*fallback);
            break;
        }
        conditional.span = span_from(start);
        return conditional;
    }

    bool parse_attributes(std::vector<AttributeSyntax> &attributes)
    {
        while (at("@")) {
            const auto &start = current();
            ++position_;
            auto name = take_name();
            if (!name)
                return false;
            std::optional<std::string> argument;
            if (consume("(")) {
                argument = take_name();
                if (!argument || !expect(")"))
                    return false;
            }
            attributes.push_back({ std::move(*name), std::move(argument), span_from(start) });
        }
        return true;
    }

    bool parse_top_decl(SourceFile &source)
    {
        if (at("test")) {
            const auto start = current();
            consume("test");
            TestDecl test;
            if (!at("{")) {
                if (at(TokenKind::String)) {
                    auto name = current().decoded_string;
                    test.name = std::move(name);
                    ++position_;
                } else if (is_value_name_token(current())) {
                    test.name = current().lexeme;
                    ++position_;
                } else {
                    report("expected test name or block");
                    return false;
                }
            }
            auto body = parse_block();
            if (!body.has_value())
                return false;
            test.body = std::move(*body);
            test.span = span_from(start);
            source.tests.push_back(std::move(test));
            return true;
        }
        std::vector<AttributeSyntax> attributes;
        if (!parse_attributes(attributes))
            return false;
        const auto &visibility_start = current();
        const bool is_private = !consume("pub");
        ExprPtr alignment;
        const bool export_decl = consume("export");
        if (export_decl) {
            if (!at(TokenKind::String) || current().decoded_string != "C") {
                report("export requires the C ABI");
                return false;
            }
            ++position_;
        }
        if (export_decl && !at("func")) {
            report("expected `func` after C export");
            return false;
        }
        bool external_decl = false;
        if (consume("extern")) {
            external_decl = true;
            if (!at(TokenKind::String) || current().decoded_string != "C") {
                report("external declarations require the C ABI as `extern \"C\" func`");
                return false;
            }
            ++position_;
            if (!at("func")) {
                report("expected `func` after external symbol");
                return false;
            }
        }
        if (!attributes.empty() && !at("func") && !at("extern") && !at("export")
            && !(at("pub") && at_next("func"))) {
            report("expected a function declaration after attributes");
            return false;
        }
        if (at("var") || at("let") || at("const")) {
            if (alignment && at("const")) {
                report("`align` cannot apply to an untyped compile-time constant");
                return false;
            }
            auto declaration = parse_binding(is_private, true, std::move(alignment));
            if (!declaration)
                return false;
            source.declarations.push_back(TopDecl { std::move(*declaration) });
            return true;
        }
        if (at("type")) {
            std::size_t after_name = position_ + 2;
            if (after_name < tokens_.size() && tokens_[after_name].lexeme == "[") {
                std::size_t depth = 0;
                do {
                    if (tokens_[after_name].lexeme == "[")
                        ++depth;
                    if (tokens_[after_name].lexeme == "]")
                        --depth;
                    ++after_name;
                } while (after_name < tokens_.size() && depth != 0);
            }
            if (after_name < tokens_.size()
                && (tokens_[after_name].lexeme == "effect"
                    || tokens_[after_name].lexeme == "error")) {
                auto effect = parse_effect_decl(is_private);
                if (!effect.has_value())
                    return false;
                source.declarations.push_back(TopDecl { std::move(*effect) });
                return true;
            }
            std::vector<FuncDecl> methods;
            auto type = parse_type_decl(is_private, std::move(alignment), methods);
            if (!type.has_value())
                return false;
            source.declarations.push_back(TopDecl { std::move(*type) });
            for (auto &method : methods)
                source.declarations.push_back(TopDecl { std::move(method) });
            return true;
        }
        if (consume("instance")) {
            const auto start = tokens_[position_ - 1];
            if (!is_private) {
                report_with_note("`pub` cannot precede `instance`",
                    "visibility is declared on the interface or effect member",
                    span_from(visibility_start));
                return false;
            }
            auto instance = std::make_shared<InstanceSyntax>();
            if (!parse_generic_parameters(*instance))
                return false;
            auto contract = parse_named_type();
            if (!contract || !expect("for"))
                return false;
            auto target = parse_type();
            if (!target || !expect("{"))
                return false;
            instance->contract = std::move(*contract);
            instance->target = std::move(*target);
            instance->first_member = source.declarations.size();
            while (!at("}") && !at_end()) {
                std::vector<AttributeSyntax> member_attributes;
                if (!parse_attributes(member_attributes))
                    return false;
                const auto &member_visibility_start = current();
                if (consume("pub")) {
                    report_with_note("`pub` cannot be used on an instance member",
                        "visibility is declared on the interface method or effect operation",
                        span_from(member_visibility_start));
                    return false;
                }
                const bool control = at("control");
                if (!control && !at("func")) {
                    report("expected func or control instance member");
                    return false;
                }
                auto member = parse_func_decl(false, false, control);
                if (!member)
                    return false;
                member->instance = instance;
                member->attributes = std::move(member_attributes);
                source.declarations.push_back(TopDecl { std::move(*member) });
            }
            if (!expect("}"))
                return false;
            instance->span = span_from(start);
            instance->member_count = source.declarations.size() - instance->first_member;
            source.instances.push_back(std::move(instance));
            return true;
        }
        if (at("func")) {
            auto function = parse_func_decl(is_private, external_decl, false, export_decl);
            if (!function.has_value())
                return false;
            function->attributes = std::move(attributes);
            if (external_decl) {
                function->external_c_abi = true;
                if (!function->external_symbol.has_value())
                    function->external_symbol = function->name;
            }
            if (export_decl) {
                function->export_symbol = function->external_symbol.value_or(function->name);
                function->external_symbol.reset();
            }
            source.declarations.push_back(TopDecl { std::move(*function) });
            return true;
        }
        if (is_value_name_token(current()) && at_next(":="))
            report("`:=` declarations are only allowed at local scope");
        else
            report("expected type, func, var, let, const, instance, or test declaration");
        return false;
    }

    std::optional<EffectDecl> parse_effect_decl(bool is_private)
    {
        const auto start = current();
        consume("type");
        auto name = take_name(true);
        if (!name.has_value())
            return std::nullopt;
        EffectDecl effect;
        effect.is_private = is_private;
        effect.name = std::move(*name);
        if (consume("[")) {
            do {
                auto parameter = take_name(true);
                if (!parameter.has_value())
                    return std::nullopt;
                effect.parameters.push_back(std::move(*parameter));
                std::optional<ConstraintExpr> constraint;
                if (consume(":")) {
                    constraint = parse_constraint();
                    if (!constraint)
                        return std::nullopt;
                }
                effect.parameter_constraints.push_back(std::move(constraint));
            } while (consume(","));
            if (!expect("]"))
                return std::nullopt;
        }
        if (consume("error"))
            effect.is_error = true;
        else if (!expect("effect"))
            return std::nullopt;
        if (!expect("{"))
            return std::nullopt;
        while (!at("}") && !at_end()) {
            const auto member_start = current();
            InterfaceMethod operation;
            if (!parse_attributes(operation.attributes))
                return std::nullopt;
            operation.is_private = !consume("pub");
            operation.is_suspending = consume("suspend");
            auto operation_name = take_name(true);
            if (!operation_name)
                return std::nullopt;
            operation.name = std::move(*operation_name);
            if (consume("[")) {
                while (!at("]") && !at_end()) {
                    const auto parameter_span
                        = SourceSpan { 0, current().begin_offset, current().end_offset };
                    auto parameter_name = take_name(true);
                    if (!parameter_name)
                        return std::nullopt;
                    std::optional<ConstraintExpr> constraint;
                    if (consume(":")) {
                        constraint = parse_constraint();
                        if (!constraint)
                            return std::nullopt;
                    }
                    operation.generic_parameters.push_back(std::move(*parameter_name));
                    operation.parameter_spans.push_back(parameter_span);
                    operation.parameter_constraints.push_back(std::move(constraint));
                    if (!consume(","))
                        break;
                }
                if (!expect("]"))
                    return std::nullopt;
            }
            if (!expect("("))
                return std::nullopt;
            if (!at(")")) {
                do {
                    auto parameter = parse_parameter();
                    if (!parameter.has_value())
                        return std::nullopt;
                    operation.parameters.push_back(std::move(*parameter));
                    if (!consume(","))
                        break;
                    if (at(")"))
                        break;
                } while (true);
            }
            if (!expect(")"))
                return std::nullopt;
            normalize_parameter_pack(operation);
            if (!effect.is_error && !at(";") && !at("}") && !at("uses")) {
                const auto result_start = current();
                if (consume("noreturn")) {
                    TypeExpr result;
                    result.kind = TypeExpr::Kind::Never;
                    result.span = span_from(result_start);
                    operation.return_type = std::move(result);
                } else {
                    operation.return_type = parse_return_type();
                    if (!operation.return_type.has_value())
                        return std::nullopt;
                }
            }
            if (effect.is_error) {
                TypeExpr never;
                never.kind = TypeExpr::Kind::Never;
                never.span = span_from(member_start);
                operation.return_type = std::move(never);
            }
            if (at("uses")) {
                report(effect.is_error ? "error operation declarations cannot specify `uses`"
                                       : "effect operation declarations cannot specify `uses`. "
                                         "Declare it on the handler implementation");
                return std::nullopt;
            }
            if (!expect(";"))
                return std::nullopt;
            operation.span = span_from(member_start);
            effect.operations.push_back(std::move(operation));
        }
        if (!expect("}"))
            return std::nullopt;
        effect.span = span_from(start);
        return effect;
    }

    bool parse_alignment(ExprPtr &alignment)
    {
        if (!expect("("))
            return false;
        alignment = parse_expression();
        return alignment && expect(")");
    }

    std::optional<TypeDecl> parse_type_decl(
        bool is_private, ExprPtr alignment, std::vector<FuncDecl> &methods)
    {
        const auto start = current();
        expect("type");
        const auto &name_start = current();
        auto name = take_name(true);
        if (!name.has_value()) {
            return std::nullopt;
        }
        const auto name_span = span_from(name_start);
        TypeDecl declaration;
        declaration.is_private = is_private;
        declaration.alignment = std::move(alignment);
        declaration.name = std::move(*name);

        if (consume("[")) {
            while (!at("]") && !at_end()) {
                auto parameter = take_name(true);
                if (!parameter.has_value()) {
                    return std::nullopt;
                }
                std::optional<ConstraintExpr> constraint;
                if (consume(":")) {
                    auto parsed_constraint = parse_constraint();
                    if (!parsed_constraint.has_value()) {
                        return std::nullopt;
                    }
                    constraint = std::move(*parsed_constraint);
                }
                declaration.parameters.push_back(std::move(*parameter));
                declaration.parameter_constraints.push_back(std::move(constraint));
                if (!consume(",")) {
                    break;
                }
            }
            if (!expect("]")) {
                return std::nullopt;
            }
        }
        if (consume("align") && !parse_alignment(declaration.alignment))
            return std::nullopt;

        if (consume("(")) {
            bool trailing_comma = false;
            do {
                const auto field_start = current();
                FieldDecl field;
                field.is_private = !consume("pub");
                auto type = parse_type();
                if (!type)
                    return std::nullopt;
                field.name = std::to_string(declaration.fields.size());
                field.type = std::move(*type);
                if (consume("align") && !parse_alignment(field.alignment))
                    return std::nullopt;
                field.span = span_from(field_start);
                declaration.fields.push_back(std::move(field));
                trailing_comma = consume(",");
            } while (trailing_comma && !at(")"));
            if (!expect(")"))
                return std::nullopt;
            if (at("enum")) {
                if (declaration.fields.size() != 1 || declaration.fields.front().alignment
                    || !declaration.fields.front().is_private || trailing_comma) {
                    report("an enum requires one unmodified underlying type");
                    return std::nullopt;
                }
                auto &underlying = declaration.underlying.emplace();
                underlying.span = declaration.fields.front().span;
                underlying.terms.push_back(std::move(declaration.fields.front().type));
                declaration.fields.clear();
            } else {
                if (declaration.alignment) {
                    report("newtype alignment follows the positional field list");
                    return std::nullopt;
                }
                if (consume("align") && !parse_alignment(declaration.alignment))
                    return std::nullopt;
                if (!at("struct")) {
                    report("expected `struct` after positional fields");
                    return std::nullopt;
                }
            }
        }

        if (consume("unknown")) {
            declaration.kind = TypeDecl::Kind::Unknown;
            if (!expect(";"))
                return std::nullopt;
            declaration.span = span_from(start);
            return declaration;
        }
        if (consume("extern")) {
            if (!at(TokenKind::String) || current().decoded_string != "C") {
                report("C record layout requires `extern \"C\" struct`");
                return std::nullopt;
            }
            ++position_;
            declaration.c_layout = true;
            if (!at("struct")) {
                report("expected `struct` after C record layout");
                return std::nullopt;
            }
        }
        if (at("struct") || at("enum")) {
            if (consume("enum")) {
                declaration.kind = TypeDecl::Kind::Enum;
            } else {
                expect("struct");
                declaration.kind
                    = declaration.fields.empty() ? TypeDecl::Kind::Struct : TypeDecl::Kind::NewType;
            }
            if (!expect("{"))
                return std::nullopt;
            while (!at("}") && !at_end()) {
                if (at("@") || at("func") || (at("pub") && at_next("func"))) {
                    std::vector<AttributeSyntax> attributes;
                    if (!parse_attributes(attributes))
                        return std::nullopt;
                    auto method = parse_func_decl(!consume("pub"));
                    if (!method)
                        return std::nullopt;
                    method->method_owner = std::make_shared<TypeExpr>();
                    method->method_owner->name = declaration.name;
                    method->method_owner->span = name_span;
                    method->attributes = std::move(attributes);
                    methods.push_back(std::move(*method));
                } else if (declaration.kind == TypeDecl::Kind::Struct) {
                    const auto field_start = current();
                    FieldDecl field;
                    field.is_private = !consume("pub");
                    auto field_name = take_name(true);
                    if (!field_name.has_value()) {
                        return std::nullopt;
                    }
                    field.name = std::move(*field_name);
                    if (!expect(":"))
                        return std::nullopt;
                    auto type = parse_type();
                    if (!type.has_value()) {
                        return std::nullopt;
                    }
                    field.type = std::move(*type);
                    if (consume("align") && !parse_alignment(field.alignment))
                        return std::nullopt;
                    if (!consume(",") && !at("}")) {
                        report("expected `,` or `}`");
                        return std::nullopt;
                    }
                    field.span = span_from(field_start);
                    declaration.fields.push_back(std::move(field));
                } else if (declaration.kind == TypeDecl::Kind::Enum) {
                    const auto variant_start = current();
                    if (at("align")) {
                        report("`align` cannot apply to an enum variant");
                        return std::nullopt;
                    }
                    VariantDecl variant;
                    auto variant_name = take_name(true);
                    if (!variant_name.has_value()) {
                        return std::nullopt;
                    }
                    variant.name = std::move(*variant_name);
                    if (consume("(")) {
                        auto payload = parse_type();
                        if (!payload.has_value() || !expect(")")) {
                            return std::nullopt;
                        }
                        variant.payload = std::move(*payload);
                    }
                    if (consume("=")) {
                        variant.value = parse_expression();
                        if (!variant.value)
                            return std::nullopt;
                    }
                    if (!consume(",") && !at("}")) {
                        report("expected `,` or `}`");
                        return std::nullopt;
                    }
                    variant.span = span_from(variant_start);
                    declaration.variants.push_back(std::move(variant));
                } else {
                    report("a newtype body can only contain methods");
                    return std::nullopt;
                }
            }
            if (!expect("}"))
                return std::nullopt;
            declaration.span = span_from(start);
            return declaration;
        }

        if (consume("interface")) {
            declaration.kind = TypeDecl::Kind::Interface;
            if (!expect("{")) {
                return std::nullopt;
            }
            while (!at("}") && !at_end()) {
                const auto member_start = current();
                std::vector<AttributeSyntax> attributes;
                if (!parse_attributes(attributes))
                    return std::nullopt;
                const bool public_method = consume("pub");
                bool method_declaration = lookahead(1).lexeme == "(";
                if (lookahead(1).lexeme == "[") {
                    method_declaration = followed_by_call(position_ + 1, "[", "]");
                }
                if (method_declaration || !attributes.empty()) {
                    auto member_name = take_name(true);
                    if (!member_name)
                        return std::nullopt;
                    InterfaceMethod method;
                    method.attributes = std::move(attributes);
                    method.name = std::move(*member_name);
                    method.is_private = !public_method;
                    if (consume("[")) {
                        while (!at("]") && !at_end()) {
                            const auto parameter_span
                                = SourceSpan { 0, current().begin_offset, current().end_offset };
                            auto parameter_name = take_name(true);
                            if (!parameter_name)
                                return std::nullopt;
                            std::optional<ConstraintExpr> constraint;
                            if (consume(":")) {
                                constraint = parse_constraint();
                                if (!constraint)
                                    return std::nullopt;
                            }
                            method.generic_parameters.push_back(std::move(*parameter_name));
                            method.parameter_spans.push_back(parameter_span);
                            method.parameter_constraints.push_back(std::move(constraint));
                            if (!consume(","))
                                break;
                        }
                        if (!expect("]"))
                            return std::nullopt;
                    }
                    if (!expect("("))
                        return std::nullopt;
                    if (!at(")")) {
                        while (true) {
                            std::optional<Parameter> parameter;
                            const auto self_offset
                                = at("*") ? (lookahead(1).lexeme == "const" ? 2U : 1U) : 0U;
                            const auto after_self = lookahead(self_offset + 1).lexeme;
                            if (method.parameters.empty() && lookahead(self_offset).lexeme == "self"
                                && (after_self == "," || after_self == ")")) {
                                const auto parameter_start = current();
                                const bool pointer = consume("*");
                                const bool read_only = pointer && consume("const");
                                consume("self");
                                TypeExpr type;
                                type.name = "Self";
                                type.span = span_from(parameter_start);
                                if (pointer) {
                                    auto pointee = std::make_shared<TypeExpr>(std::move(type));
                                    type = { };
                                    type.kind = TypeExpr::Kind::Pointer;
                                    type.read_only = read_only;
                                    type.element = std::move(pointee);
                                    type.span = span_from(parameter_start);
                                }
                                parameter = Parameter { "self",
                                    ConstraintExpr {
                                        { std::move(type) }, span_from(parameter_start) },
                                    false, span_from(parameter_start) };
                            } else {
                                parameter = parse_parameter();
                            }
                            if (!parameter.has_value())
                                return std::nullopt;
                            if (parameter->variadic && !at(",") && !at(")")) {
                                report("variadic parameter must be last");
                                return std::nullopt;
                            }
                            method.parameters.push_back(std::move(*parameter));
                            if (!consume(","))
                                break;
                            if (at(")"))
                                break;
                            if (method.parameters.back().variadic) {
                                report("variadic parameter must be last");
                                return std::nullopt;
                            }
                        }
                    }
                    if (!expect(")"))
                        return std::nullopt;
                    normalize_parameter_pack(method);
                    if (!at(";") && !at("}") && !at("uses") && !at_end()) {
                        const auto result_start = current();
                        if (consume("noreturn")) {
                            TypeExpr result;
                            result.kind = TypeExpr::Kind::Never;
                            result.span = span_from(result_start);
                            method.return_type = std::move(result);
                        } else {
                            auto return_type = parse_return_type();
                            if (!return_type.has_value())
                                return std::nullopt;
                            method.return_type = std::move(*return_type);
                        }
                    }
                    if (consume("uses")) {
                        method.uses = parse_effect_set();
                        if (!method.uses.has_value())
                            return std::nullopt;
                    }
                    if (!expect(";"))
                        return std::nullopt;
                    method.span = span_from(member_start);
                    declaration.interface_methods.push_back(std::move(method));
                } else {
                    if (public_method) {
                        report("`pub` may only be used on an interface method");
                        return std::nullopt;
                    }
                    auto embedded = parse_named_type();
                    if (!embedded)
                        return std::nullopt;
                    declaration.embedded_interfaces.push_back(std::move(*embedded));
                    if (!expect(";"))
                        return std::nullopt;
                }
            }
            if (!expect("}"))
                return std::nullopt;
            declaration.span = span_from(start);
            return declaration;
        }

        if (!consume("=")) {
            report("expected a type declaration body or `=` for an alias");
            return std::nullopt;
        }
        declaration.kind = TypeDecl::Kind::Alias;
        auto underlying = parse_constraint();
        if (!underlying.has_value() || !expect(";")) {
            return std::nullopt;
        }
        declaration.underlying = std::move(*underlying);
        declaration.span = span_from(start);
        return declaration;
    }

    bool parse_generic_parameters(auto &declaration)
    {
        if (!consume("["))
            return true;
        while (!at("]") && !at_end()) {
            const bool pack = consume("...");
            const auto start = current();
            auto name = take_name(true);
            if (!name)
                return false;
            if constexpr (requires { declaration.parameter_spans; })
                declaration.parameter_spans.push_back(span_from(start));
            std::optional<ConstraintExpr> constraint;
            if (consume(":")) {
                constraint = parse_constraint();
                if (!constraint)
                    return false;
            }
            declaration.generic_parameters.push_back(std::move(*name));
            declaration.generic_parameter_packs.push_back(pack);
            declaration.parameter_constraints.push_back(std::move(constraint));
            if (!consume(",") || pack)
                break;
        }
        return expect("]");
    }

    std::optional<FuncDecl> parse_func_decl(
        bool is_private, bool external = false, bool control = false, bool exported = false)
    {
        const auto start = current();
        if (!expect(control ? "control" : "func"))
            return std::nullopt;
        FuncDecl declaration;
        declaration.is_control = control;
        declaration.is_private = is_private;
        auto name = take_name(true);
        if (!name.has_value()) {
            return std::nullopt;
        }
        if (at(".")) {
            report("declare methods inside their type body using an unqualified name");
            return std::nullopt;
        }
        declaration.name = std::move(*name);
        if (!external && !parse_generic_parameters(declaration))
            return std::nullopt;
        if (!expect("(")) {
            return std::nullopt;
        }
        if (!at(")")) {
            while (true) {
                auto parameter = parse_parameter();
                if (!parameter.has_value()) {
                    return std::nullopt;
                }
                declaration.parameters.push_back(std::move(*parameter));
                if (!consume(",")) {
                    break;
                }
                if (external && consume("...")) {
                    declaration.c_variadic = true;
                    break;
                }
                if (at(")"))
                    break;
                if (declaration.parameters.back().variadic) {
                    report("variadic parameter must be last");
                    return std::nullopt;
                }
            }
        }
        if (!expect(")")) {
            return std::nullopt;
        }
        normalize_parameter_pack(declaration);
        if (!at("{") && !at("uses") && !at("as") && !at(";") && !at(TokenKind::Semicolon)) {
            const auto result_start = current();
            if (consume("noreturn")) {
                TypeExpr result;
                result.kind = TypeExpr::Kind::Never;
                result.span = span_from(result_start);
                declaration.return_type = std::move(result);
            } else {
                auto return_type = parse_return_type();
                if (!return_type.has_value()) {
                    return std::nullopt;
                }
                declaration.return_type = std::move(*return_type);
            }
        }
        if (consume("uses")) {
            declaration.uses = parse_effect_set();
            if (!declaration.uses.has_value())
                return std::nullopt;
        }
        if (external || exported) {
            if (consume("as")) {
                if (!at(TokenKind::String)) {
                    report("expected a string literal after `as`");
                    return std::nullopt;
                }
                declaration.external_symbol = current().decoded_string;
                ++position_;
            }
        }
        if (external) {
            if (!expect(";"))
                return std::nullopt;
        } else {
            auto body = parse_block();
            if (!body.has_value()) {
                return std::nullopt;
            }
            declaration.body = std::move(*body);
        }
        declaration.span = span_from(start);
        return declaration;
    }

    std::optional<std::vector<TypeExpr>> parse_effect_set()
    {
        if (!expect("{"))
            return std::nullopt;
        std::vector<TypeExpr> effects;
        while (!at("}") && !at_end()) {
            auto effect = parse_named_type();
            if (!effect.has_value())
                return std::nullopt;
            effects.push_back(std::move(*effect));
            if (!consume(","))
                break;
        }
        if (!expect("}"))
            return std::nullopt;
        return effects;
    }

    std::optional<Parameter> parse_parameter()
    {
        const auto start = current();
        const bool is_const = consume("const");
        auto name = take_name(true);
        if (!name.has_value()) {
            return std::nullopt;
        }
        if (!expect(":"))
            return std::nullopt;
        const bool variadic = consume("...");
        auto type = parse_constraint();
        if (!type.has_value()) {
            return std::nullopt;
        }
        return Parameter { std::move(*name), std::move(*type), variadic, span_from(start),
            is_const };
    }

    std::optional<TypeExpr> parse_named_type(bool type_pattern = false)
    {
        const auto start = current();
        auto name = take_name();
        if (!name.has_value()) {
            return std::nullopt;
        }
        TypeExpr type;
        type.kind = TypeExpr::Kind::Named;
        type.name = std::move(*name);
        if (consume(".")) {
            auto member = take_name(true);
            if (!member.has_value())
                return std::nullopt;
            type.qualifier = std::move(type.name);
            type.name = std::move(*member);
        }
        if (consume("[")) {
            while (!at("]") && !at_end()) {
                auto argument = parse_generic_argument("]", type_pattern);
                if (!argument.has_value()) {
                    return std::nullopt;
                }
                type.generic_arguments.push_back(std::move(*argument));
                if (!consume(",")) {
                    break;
                }
            }
            if (!expect("]")) {
                return std::nullopt;
            }
        }
        type.span = span_from(start);
        return type;
    }

    std::optional<ConstraintExpr> parse_constraint(
        bool allow_omitted_length = false, bool allow_composition = true)
    {
        const auto start = current();
        ConstraintExpr result;
        do {
            auto term = parse_type(allow_omitted_length && result.terms.empty());
            if (!term)
                return std::nullopt;
            result.terms.emplace_back(std::move(*term));
        } while (allow_composition && consume("+"));
        result.span = span_from(start);
        return result;
    }

    std::optional<TypeExpr> parse_function_type_parameter()
    {
        // A function type's optional parameter name introduces no binding.
        if (is_value_name_token(current()) && at_next(":"))
            position_ += 2;
        return parse_type();
    }

    std::optional<TypeExpr> parse_type(bool allow_omitted_length = false, bool type_pattern = false)
    {
        const auto start = current();
        if (consume("typeof")) {
            if (!expect("("))
                return std::nullopt;
            auto operand = parse_generic_argument(")");
            if (!operand || !expect(")"))
                return std::nullopt;
            TypeExpr type;
            type.kind = TypeExpr::Kind::TypeOf;
            type.queried_expression = std::move(operand->expression);
            type.queried_type = std::move(operand->type);
            type.span = span_from(start);
            return type;
        }
        if (consume("unknown")) {
            report("`unknown` is only allowed in an unknown type declaration");
            return std::nullopt;
        }
        if (consume("func")) {
            if (!expect("("))
                return std::nullopt;
            TypeExpr type;
            type.kind = TypeExpr::Kind::Function;
            while (!at(")") && !at_end()) {
                auto parameter = parse_function_type_parameter();
                if (!parameter)
                    return std::nullopt;
                GenericArgumentSyntax argument;
                argument.type = std::make_shared<TypeExpr>(std::move(*parameter));
                type.generic_arguments.push_back(std::move(argument));
                if (!consume(","))
                    break;
            }
            if (!expect(")"))
                return std::nullopt;
            TypeExpr result;
            result.kind = TypeExpr::Kind::Tuple;
            if (!at(";") && !at(",") && !at(")") && !at("}") && !at("=") && !at("{") && !at("]")
                && !at("uses") && !at("as")) {
                auto parsed = parse_type();
                if (!parsed)
                    return std::nullopt;
                result = std::move(*parsed);
            }
            if (consume("uses")) {
                auto effects = parse_effect_set();
                if (!effects)
                    return std::nullopt;
                type.function_effects = std::move(*effects);
            }
            type.element = std::make_shared<TypeExpr>(std::move(result));
            type.span = span_from(start);
            return type;
        }
        if (consume("extern")) {
            if (!at(TokenKind::String) || current().decoded_string != "C") {
                report("function pointer types require the C ABI");
                return std::nullopt;
            }
            ++position_;
            if (!expect("func") || !expect("("))
                return std::nullopt;
            TypeExpr type;
            type.kind = TypeExpr::Kind::CFunction;
            while (!at(")") && !at_end()) {
                if (consume("...")) {
                    type.c_variadic = true;
                    break;
                }
                auto parameter = parse_function_type_parameter();
                if (!parameter)
                    return std::nullopt;
                GenericArgumentSyntax argument;
                argument.type = std::make_shared<TypeExpr>(std::move(*parameter));
                type.generic_arguments.push_back(std::move(argument));
                if (!consume(","))
                    break;
            }
            if (!expect(")"))
                return std::nullopt;
            TypeExpr result;
            result.kind = TypeExpr::Kind::Tuple;
            if (!at(";") && !at(",") && !at(")") && !at("}") && !at("=") && !at("{") && !at("]")
                && !at("uses") && !at("as")) {
                if (consume("noreturn"))
                    result.kind = TypeExpr::Kind::Never;
                else {
                    auto parsed = parse_type();
                    if (!parsed)
                        return std::nullopt;
                    result = std::move(*parsed);
                }
            }
            type.element = std::make_shared<TypeExpr>(std::move(result));
            type.span = span_from(start);
            return type;
        }
        if (at("noreturn")) {
            report("`noreturn` is only allowed as a function or operation result");
            return std::nullopt;
        }
        if (consume("(")) {
            TypeExpr type;
            type.kind = TypeExpr::Kind::Tuple;
            if (!consume(")")) {
                while (!at(")") && !at_end()) {
                    const auto rest_start = current();
                    if (consume("...")) {
                        if (!type_pattern && at(TokenKind::Identifier)) {
                            auto parameter = parse_named_type();
                            if (!parameter)
                                return std::nullopt;
                            GenericArgumentSyntax argument;
                            argument.type = std::make_shared<TypeExpr>(std::move(*parameter));
                            argument.expansion = true;
                            argument.span = span_from(rest_start);
                            type.generic_arguments.emplace_back(std::move(argument));
                            consume(",");
                            break;
                        }
                        if (!type_pattern) {
                            report("tuple rest syntax is only allowed in type patterns");
                            return std::nullopt;
                        }
                        TypeExpr::TupleRestPattern rest;
                        if (!at(",") && !at(")")) {
                            if (type.generic_arguments.empty()) {
                                report("tuple rest binding requires a prefix");
                                return std::nullopt;
                            }
                            rest.binding = take_name();
                            if (!rest.binding)
                                return std::nullopt;
                        }
                        rest.span = span_from(rest_start);
                        type.tuple_rest = std::move(rest);
                        consume(",");
                        if (!at(")")) {
                            report("tuple rest pattern must be last");
                            return std::nullopt;
                        }
                        break;
                    }
                    auto child = parse_type(false, type_pattern);
                    if (!child)
                        return std::nullopt;
                    if (type.generic_arguments.empty() && !at(",")) {
                        if (!expect(")"))
                            return std::nullopt;
                        child->span = span_from(start);
                        return child;
                    }
                    GenericArgumentSyntax argument;
                    argument.type = std::make_shared<TypeExpr>(std::move(*child));
                    type.generic_arguments.emplace_back(std::move(argument));
                    if (!consume(","))
                        break;
                }
                if (!expect(")"))
                    return std::nullopt;
            }
            type.span = span_from(start);
            return type;
        }
        if (consume("*")) {
            const bool read_only = consume("const");
            auto pointee = parse_type(false, type_pattern);
            if (!pointee.has_value()) {
                return std::nullopt;
            }
            TypeExpr type;
            type.kind = TypeExpr::Kind::Pointer;
            type.read_only = read_only;
            type.element = std::make_shared<TypeExpr>(std::move(*pointee));
            type.span = span_from(start);
            return type;
        }
        if (consume("[")) {
            if (consume("]")) {
                const bool read_only = consume("const");
                auto element = parse_type(false, type_pattern);
                if (!element.has_value())
                    return std::nullopt;
                TypeExpr type;
                type.kind = TypeExpr::Kind::Slice;
                type.read_only = read_only;
                type.element = std::make_shared<TypeExpr>(std::move(*element));
                type.span = span_from(start);
                return type;
            }
            const bool omitted_length = consume("_");
            if (omitted_length && !allow_omitted_length && !type_pattern) {
                report("inferred array length is only allowed in array literals and initialized "
                       "variable declarations");
                return std::nullopt;
            }
            ExprPtr length;
            if (!omitted_length) {
                length = parse_expression();
                if (!length)
                    return std::nullopt;
            }
            if (!expect("]"))
                return std::nullopt;
            auto element = parse_type(false, type_pattern);
            if (!element.has_value()) {
                return std::nullopt;
            }
            TypeExpr type;
            type.kind = TypeExpr::Kind::Array;
            type.omitted_array_length = omitted_length;
            if (length)
                type.array_length = std::shared_ptr<Expr>(std::move(length));
            type.element = std::make_shared<TypeExpr>(std::move(*element));
            type.span = span_from(start);
            return type;
        }
        return parse_named_type(type_pattern);
    }

    std::optional<TypeExpr> parse_return_type() { return parse_type(); }

    std::optional<GenericArgumentSyntax> parse_generic_argument(
        std::string_view closing = "]", bool type_pattern = false)
    {
        const bool expansion = consume("...");
        const auto start = position_;
        const auto errors = diagnostics_.size();
        GenericArgumentSyntax argument;
        argument.expansion = expansion;
        if (!at("true") && !at("false")) {
            if (auto type = parse_type(false, type_pattern); type && (at(",") || at(closing))) {
                const auto end = position_;
                argument.span = type->span;
                argument.type = std::make_shared<TypeExpr>(std::move(*type));
                position_ = start;
                auto expression = parse_expression();
                if (expression && position_ == end)
                    argument.expression = std::shared_ptr<Expr>(std::move(expression));
                position_ = end;
                diagnostics_.rollback(errors);
                return argument;
            }
        }
        position_ = start;
        diagnostics_.rollback(errors);
        auto expression = parse_expression();
        if (!expression)
            return std::nullopt;
        argument.span = expression->span;
        argument.expression = std::shared_ptr<Expr>(std::move(expression));
        return argument;
    }

    std::optional<std::vector<StmtPtr>> parse_block()
    {
        if (!expect("{")) {
            return std::nullopt;
        }
        std::vector<StmtPtr> statements;
        while (!at("}") && !at_end()) {
            auto statement = parse_statement();
            if (!statement.has_value()) {
                return std::nullopt;
            }
            statements.push_back(std::move(*statement));
        }
        if (!expect("}")) {
            return std::nullopt;
        }
        return statements;
    }

    std::optional<VarDecl> parse_binding(
        bool is_private = false, bool module_scope = false, ExprPtr alignment = nullptr)
    {
        const auto start = current();
        const auto kind = consume("const") ? VarDecl::Kind::Const
            : consume("let")               ? VarDecl::Kind::Let
                                           : VarDecl::Kind::Var;
        if (kind == VarDecl::Kind::Var)
            consume("var");
        auto name = take_name(true);
        if (!name)
            return std::nullopt;
        if (module_scope && kind == VarDecl::Kind::Const && at("[")) {
            report("generic constant parameters require `(...)` instead of `[...]`");
            return std::nullopt;
        }
        VarDecl declaration;
        declaration.kind = kind;
        declaration.is_private = is_private;
        declaration.alignment = std::move(alignment);
        declaration.name = std::move(*name);
        if (consume("(")) {
            if (!module_scope || kind != VarDecl::Kind::Const) {
                report("generic constants must be declared at module scope");
                return std::nullopt;
            }
            bool saw_variadic_parameter = false;
            do {
                const auto parameter_start = current();
                const bool variadic_parameter = consume("...");
                if (saw_variadic_parameter) {
                    report("variadic generic parameter must be last");
                    return std::nullopt;
                }
                auto parameter = take_name(true);
                if (!parameter)
                    return std::nullopt;
                declaration.generic_parameters.emplace_back(std::move(*parameter));
                declaration.generic_parameter_packs.push_back(variadic_parameter);
                std::optional<ConstraintExpr> constraint;
                if (consume(":")) {
                    constraint = parse_constraint();
                    if (!constraint)
                        return std::nullopt;
                }
                declaration.parameter_constraints.emplace_back(std::move(constraint));
                declaration.parameter_spans.emplace_back(span_from(parameter_start));
                saw_variadic_parameter = variadic_parameter;
                if (!consume(","))
                    break;
                if (saw_variadic_parameter && !at(")")) {
                    report("variadic generic parameter must be last");
                    return std::nullopt;
                }
            } while (!at(")"));
            if (!expect(")"))
                return std::nullopt;
        }
        if (consume(":")) {
            auto type = parse_constraint(true);
            if (!type)
                return std::nullopt;
            declaration.declared_type = std::move(*type);
            if (consume("align") && !parse_alignment(declaration.alignment))
                return std::nullopt;
        }
        if (consume("=")) {
            if (!declaration.generic_parameters.empty() && at("{")) {
                declaration.body = parse_block();
                if (!declaration.body)
                    return std::nullopt;
            } else {
                declaration.expression = parse_expression();
                if (!declaration.expression)
                    return std::nullopt;
            }
        } else if (declaration.declared_type && declaration.declared_type->inferred_length()) {
            report("inferred array length requires an initializer");
            return std::nullopt;
        }
        if (!declaration.expression && !declaration.body && !declaration.declared_type) {
            report("binding requires a type annotation or initializer");
            return std::nullopt;
        }
        if (kind != VarDecl::Kind::Var) {
            if (!declaration.expression && !declaration.body) {
                report(kind == VarDecl::Kind::Const ? "const declaration requires an initializer"
                                                    : "let declaration requires an initializer");
                return std::nullopt;
            }
        }
        if (!expect(";"))
            return std::nullopt;
        declaration.span = span_from(start);
        return declaration;
    }

    std::optional<StmtPtr> parse_statement()
    {
        if (at("...")) {
            const auto start = current();
            consume("...");
            auto iterable = parse_expression(0, true);
            if (!iterable || !expect("|"))
                return std::nullopt;
            const auto take_binding = [&]() -> std::optional<std::string> {
                if (at("_")) {
                    consume("_");
                    return std::string("_");
                }
                return take_name(true);
            };
            auto item = take_binding();
            if (!item)
                return std::nullopt;
            std::optional<std::string> index;
            if (consume(",")) {
                index = std::move(item);
                item = take_binding();
                if (!item)
                    return std::nullopt;
            }
            if (!expect("|") || !at("{"))
                return std::nullopt;
            auto body = parse_block();
            if (!body)
                return std::nullopt;
            auto statement = std::make_shared<Stmt>();
            statement->kind = Stmt::Kind::CompileTimeExpansion;
            statement->expression = std::move(iterable);
            statement->expansion_index = std::move(index);
            statement->expansion_item = std::move(*item);
            statement->body = std::move(*body);
            statement->span = span_from(start);
            return statement;
        }
        if (at("{")) {
            const auto start = current();
            auto body = parse_block();
            if (!body)
                return std::nullopt;
            auto statement = std::make_shared<Stmt>();
            if (at("|>") || at("catch")) {
                statement->kind = Stmt::Kind::Expression;
                auto expression = parse_block_expression(start, std::move(*body));
                if (!expression)
                    return std::nullopt;
                statement->expression = parse_effect_suffix(std::move(expression));
                if (!statement->expression || !expect(";"))
                    return std::nullopt;
            } else {
                statement->kind = Stmt::Kind::Block;
                statement->body = std::move(*body);
            }
            statement->span = span_from(start);
            return statement;
        }
        if (at("if")) {
            auto statement = parse_if_statement();
            if (!statement.has_value())
                return std::nullopt;
            return statement;
        }
        if (at("while")) {
            auto statement = parse_while_statement();
            if (!statement.has_value())
                return std::nullopt;
            return statement;
        }
        if (at("switch")) {
            auto statement = parse_switch_statement();
            if (!statement.has_value())
                return std::nullopt;
            return statement;
        }
        if (at("break")) {
            const auto start = current();
            consume("break");
            if (!expect(";")) {
                return std::nullopt;
            }
            auto statement = std::make_shared<Stmt>();
            statement->kind = Stmt::Kind::Break;
            statement->span = span_from(start);
            return statement;
        }
        if (at("continue")) {
            const auto start = current();
            consume("continue");
            if (!expect(";")) {
                return std::nullopt;
            }
            auto statement = std::make_shared<Stmt>();
            statement->kind = Stmt::Kind::Continue;
            statement->span = span_from(start);
            return statement;
        }
        if (at("defer")) {
            const auto start = current();
            consume("defer");
            auto statement = std::make_shared<Stmt>();
            statement->kind = Stmt::Kind::Defer;
            statement->expression = parse_expression();
            if (!statement->expression || !expect(";"))
                return std::nullopt;
            statement->span = span_from(start);
            return statement;
        }
        if (at("return")) {
            const auto start = current();
            consume("return");
            auto statement = std::make_shared<Stmt>();
            statement->kind = Stmt::Kind::Return;
            if (!at(";") && !at("}")) {
                statement->expression = parse_expression();
                if (!statement->expression) {
                    return std::nullopt;
                }
            }
            if (!expect(";")) {
                return std::nullopt;
            }
            statement->span = span_from(start);
            return statement;
        }
        ExprPtr alignment;
        if (at("var") || at("let") || at("const")) {
            auto declaration = parse_binding(false, false, std::move(alignment));
            if (!declaration)
                return std::nullopt;
            auto statement = std::make_shared<Stmt>();
            statement->kind = Stmt::Kind::Declaration;
            statement->span = declaration->span;
            statement->declaration = std::move(*declaration);
            return statement;
        }
        if (is_value_name_token(current()) && at_next(":=")) {
            const auto start = current();
            VarDecl declaration;
            declaration.name = *take_name(true);
            consume(":=");
            declaration.expression = parse_expression();
            if (!declaration.expression || !expect(";"))
                return std::nullopt;
            declaration.span = span_from(start);
            auto statement = std::make_shared<Stmt>();
            statement->kind = Stmt::Kind::Declaration;
            statement->span = declaration.span;
            statement->declaration = std::move(declaration);
            return statement;
        }

        auto expression = parse_expression();
        if (!expression) {
            return std::nullopt;
        }
        if (const auto *op = find_operator(current().lexeme, OperatorContext::Assignment)) {
            auto statement = std::make_shared<Stmt>();
            statement->assignment_operator = op->operation;
            ++position_;
            statement->kind = Stmt::Kind::Assignment;
            const auto begin = expression->span.begin_offset;
            statement->expression = std::move(expression);
            statement->second_expression = parse_expression();
            if (!statement->second_expression || !expect(";")) {
                return std::nullopt;
            }
            statement->span = { 0, begin, statement->second_expression->span.end_offset };
            return statement;
        }
        auto statement = std::make_shared<Stmt>();
        statement->kind = Stmt::Kind::Expression;
        statement->expression = std::move(expression);
        if (!expect(";")) {
            return std::nullopt;
        }
        statement->span = statement->expression->span;
        return statement;
    }

    [[nodiscard]] bool at_next(std::string_view lexeme) const
    {
        return lookahead(1).lexeme == lexeme;
    }

    std::optional<StmtPtr> parse_if_statement()
    {
        const auto start = current();
        expect("if");
        auto statement = std::make_shared<Stmt>();
        statement->kind = Stmt::Kind::If;
        statement->expression = parse_condition_expression();
        const bool has_pattern = consume("case");
        if (has_pattern) {
            statement->pattern = parse_enum_pattern();
        }
        auto body = parse_block();
        if (!statement->expression || (has_pattern && !statement->pattern) || !body.has_value()) {
            return std::nullopt;
        }
        statement->body = std::move(*body);
        if (consume("else")) {
            if (at("if")) {
                auto nested = parse_if_statement();
                if (!nested.has_value()) {
                    return std::nullopt;
                }
                statement->else_body.push_back(std::move(*nested));
            } else {
                auto else_body = parse_block();
                if (!else_body.has_value()) {
                    return std::nullopt;
                }
                statement->else_body = std::move(*else_body);
            }
        }
        statement->span = span_from(start);
        return statement;
    }

    std::optional<StmtPtr> parse_while_statement()
    {
        const auto start = current();
        expect("while");
        auto statement = std::make_shared<Stmt>();
        statement->kind = Stmt::Kind::While;
        statement->expression = parse_condition_expression();
        auto body = parse_block();
        if (!statement->expression || !body.has_value()) {
            return std::nullopt;
        }
        statement->body = std::move(*body);
        statement->span = span_from(start);
        return statement;
    }

    std::optional<StmtPtr> parse_switch_statement()
    {
        const auto start = current();
        expect("switch");
        auto statement = std::make_shared<Stmt>();
        statement->kind = Stmt::Kind::Switch;
        statement->expression = parse_condition_expression();
        if (!statement->expression || !expect("{")) {
            return std::nullopt;
        }
        while (!at("}") && !at_end()) {
            if (!expect("case")) {
                return std::nullopt;
            }
            SwitchCase clause;
            const auto pattern_start = position_;
            if (consume("_")) {
                clause.wildcard = true;
            } else {
                const auto parse_enum = [&]() {
                    const auto errors = diagnostics_.size();
                    auto pattern = parse_enum_pattern();
                    const auto end = position_;
                    const bool accepted = pattern && at(":");
                    position_ = pattern_start;
                    diagnostics_.rollback(errors);
                    if (accepted)
                        clause.pattern = std::move(*pattern);
                    return accepted ? end : pattern_start;
                };
                const auto parse_value = [&]() {
                    const auto errors = diagnostics_.size();
                    auto value = parse_expression();
                    const auto end = position_;
                    const bool accepted = value && at(":");
                    position_ = pattern_start;
                    diagnostics_.rollback(errors);
                    if (accepted)
                        clause.value = std::shared_ptr<Expr>(std::move(value));
                    return accepted ? end : pattern_start;
                };
                const auto enum_end = parse_enum();
                const auto value_end = parse_value();
                if (enum_end == pattern_start && value_end == pattern_start) {
                    report("expected an enum pattern or constant value");
                    return std::nullopt;
                }
                position_ = std::max(enum_end, value_end);
            }
            if (!expect(":")) {
                return std::nullopt;
            }
            while (!at("case") && !at("}") && !at_end()) {
                auto body_statement = parse_statement();
                if (!body_statement.has_value()) {
                    return std::nullopt;
                }
                clause.body.push_back(std::move(*body_statement));
            }
            statement->cases.push_back(std::move(clause));
        }
        if (!expect("}")) {
            return std::nullopt;
        }
        statement->span = span_from(start);
        return statement;
    }

    std::optional<EnumPattern> parse_enum_pattern()
    {
        const auto start = current();
        auto first_name = take_name();
        if (!first_name.has_value())
            return std::nullopt;
        std::optional<TypeExpr> enum_type;
        std::string variant = std::move(*first_name);
        if (consume(".")) {
            TypeExpr type;
            type.kind = TypeExpr::Kind::Named;
            type.name = variant;
            auto member = take_name();
            if (!member.has_value())
                return std::nullopt;
            if (at("[") || at(".")) {
                type.qualifier = std::move(type.name);
                type.name = std::move(*member);
                if (consume("[")) {
                    while (!at("]") && !at_end()) {
                        auto argument = parse_generic_argument();
                        if (!argument.has_value())
                            return std::nullopt;
                        type.generic_arguments.push_back(std::move(*argument));
                        if (!consume(","))
                            break;
                    }
                    if (!expect("]"))
                        return std::nullopt;
                }
                if (!expect("."))
                    return std::nullopt;
                member = take_name();
                if (!member.has_value())
                    return std::nullopt;
            }
            enum_type = std::move(type);
            variant = std::move(*member);
        } else if (consume("[")) {
            TypeExpr type;
            type.kind = TypeExpr::Kind::Named;
            type.name = variant;
            while (!at("]") && !at_end()) {
                auto argument = parse_generic_argument();
                if (!argument.has_value())
                    return std::nullopt;
                type.generic_arguments.push_back(std::move(*argument));
                if (!consume(","))
                    break;
            }
            if (!expect("]"))
                return std::nullopt;
            if (!expect("."))
                return std::nullopt;
            auto member = take_name();
            if (!member.has_value())
                return std::nullopt;
            enum_type = std::move(type);
            variant = std::move(*member);
        }
        std::optional<std::string> binding;
        bool discard = false;
        if (consume("(")) {
            if (consume("_")) {
                discard = true;
            } else {
                auto name = take_name(true);
                if (!name.has_value())
                    return std::nullopt;
                binding = std::move(*name);
            }
            if (!expect(")"))
                return std::nullopt;
        }
        const auto end = position_ == 0 ? start.end_offset : tokens_[position_ - 1].end_offset;
        return EnumPattern { std::move(enum_type), std::move(variant), std::move(binding), discard,
            { 0, start.begin_offset, end }, { 0, start.begin_offset, end } };
    }

    ExprPtr parse_condition_expression()
    {
        const bool previous = std::exchange(parsing_condition_, true);
        auto expression = parse_expression();
        parsing_condition_ = previous;
        return expression;
    }

    ExprPtr parse_expression(int minimum_precedence = 0, bool stop_at_pipe = false)
    {
        auto left = parse_unary();
        if (!left) {
            return nullptr;
        }
        while (current().kind == TokenKind::Operator || at("is")) {
            if (stop_at_pipe && at("|"))
                break;
            const auto *op = find_operator(current().lexeme, OperatorContext::Binary);
            if (!op || op->precedence < minimum_precedence) {
                break;
            }
            if (op->operation == SyntaxOperator::TypeIs) {
                if (left->kind == Expr::Kind::TypePredicate) {
                    report("type predicates cannot be chained");
                    return nullptr;
                }
                ++position_;
                auto pattern = parse_type(false, true);
                if (!pattern)
                    return nullptr;
                auto predicate = std::make_shared<Expr>();
                predicate->kind = Expr::Kind::TypePredicate;
                predicate->children.push_back(std::move(left));
                predicate->type_pattern = std::move(*pattern);
                predicate->span = { 0, predicate->children.front()->span.begin_offset,
                    predicate->type_pattern->span.end_offset };
                left = std::move(predicate);
                continue;
            }
            ++position_;
            auto right = parse_expression(op->precedence + 1, stop_at_pipe);
            if (!right) {
                return nullptr;
            }
            auto expression = std::make_shared<Expr>();
            expression->kind = Expr::Kind::Binary;
            expression->syntax_operator = op->operation;
            expression->span = { 0, left->span.begin_offset, right->span.end_offset };
            expression->children.push_back(std::move(left));
            expression->children.push_back(std::move(right));
            left = std::move(expression);
        }
        if (minimum_precedence != 0)
            return left;
        return parse_effect_suffix(std::move(left));
    }

    ExprPtr parse_block_expression(const Token &start, std::vector<StmtPtr> body)
    {
        auto expression = std::make_shared<Expr>();
        expression->body = std::move(body);
        if (consume("|>")) {
            expression->kind = Expr::Kind::Handle;
            expression->handler = parse_expression(1);
            if (!expression->handler)
                return nullptr;
        } else {
            expression->kind = Expr::Kind::Block;
        }
        expression->span = span_from(start);
        return expression;
    }

    ExprPtr parse_effect_suffix(ExprPtr left)
    {
        while (consume("|>")) {
            auto handled = std::make_shared<Expr>();
            handled->kind = Expr::Kind::Handle;
            handled->span.begin_offset = left->span.begin_offset;
            handled->children.push_back(std::move(left));
            auto provider = parse_expression(1);
            if (!provider)
                return nullptr;
            handled->handler = std::move(provider);
            handled->span.end_offset = position_ == 0 ? 0 : tokens_[position_ - 1].end_offset;
            left = std::move(handled);
        }
        while (consume("catch")) {
            const auto start = left->span.begin_offset;
            auto caught = std::make_shared<Expr>();
            caught->kind = Expr::Kind::Catch;
            caught->children.push_back(std::move(left));
            const auto parse_clause = [&]() -> std::shared_ptr<CatchClause> {
                auto clause = std::make_shared<CatchClause>();
                const auto clause_start = current();
                if (consume("_")) {
                    clause->wildcard = true;
                } else {
                    clause->operation = parse_postfix(CallKind::CatchPattern);
                    if (!clause->operation)
                        return { };
                }
                if (!expect("=>"))
                    return { };
                const bool statement_block = at("{") && !block_followed_by_pipeline();
                if (statement_block) {
                    clause->body = parse_block();
                    if (!clause->body)
                        return { };
                } else {
                    clause->value = parse_expression();
                    if (!clause->value)
                        return { };
                }
                clause->span = span_from(clause_start);
                return clause;
            };

            if (consume("{")) {
                while (!at("}") && !at_end()) {
                    auto clause = parse_clause();
                    if (!clause)
                        return nullptr;
                    const bool statement_block = clause->body.has_value();
                    caught->catch_clauses.push_back(std::move(clause));
                    if (consume(","))
                        continue;
                    if (!statement_block && !at("}")) {
                        report("expected `,` between catch clauses");
                        return nullptr;
                    }
                }
                if (!expect("}"))
                    return nullptr;
            } else {
                auto clause = parse_clause();
                if (!clause)
                    return nullptr;
                caught->catch_clauses.push_back(std::move(clause));
            }
            caught->span = { 0, start, position_ == 0 ? 0 : tokens_[position_ - 1].end_offset };
            left = std::move(caught);
        }
        return left;
    }

    ExprPtr parse_unary()
    {
        if (at("*") && lookahead(1).lexeme == "const") {
            auto type = parse_type();
            if (!type)
                return nullptr;
            auto expression = std::make_shared<Expr>();
            expression->kind = Expr::Kind::TypeConstructor;
            expression->span = type->span;
            expression->type_expression = std::move(*type);
            return expression;
        }
        if (const auto *op = find_operator(current().lexeme, OperatorContext::Unary)) {
            const auto start = current();
            ++position_;
            auto child = parse_unary();
            if (!child) {
                return nullptr;
            }
            auto expression = std::make_shared<Expr>();
            expression->kind = Expr::Kind::Unary;
            expression->syntax_operator = op->operation;
            expression->span = span_from(start, child->span);
            expression->children.push_back(std::move(child));
            return expression;
        }
        return parse_postfix();
    }

    enum class CallKind { Expression, CatchPattern };

    ExprPtr parse_postfix(CallKind kind = CallKind::Expression)
    {
        auto expression = parse_primary(kind);
        if (!expression) {
            return nullptr;
        }
        while (true) {
            if (consume("[")) {
                auto application = std::make_shared<Expr>();
                application->kind = Expr::Kind::Bracket;
                application->span.begin_offset = expression->span.begin_offset;
                application->children.push_back(std::move(expression));
                if (at("..")) {
                    auto zero = std::make_shared<Expr>();
                    zero->kind = Expr::Kind::Integer;
                    zero->value = "0";
                    zero->integer_value = BigInt(0);
                    zero->span = { 0, current().begin_offset, current().end_offset };
                    application->children.emplace_back(std::move(zero));
                } else if (!at("]")) {
                    auto argument = parse_generic_argument();
                    if (!argument)
                        return nullptr;
                    application->generic_arguments.emplace_back(std::move(*argument));
                }
                if (consume("..")) {
                    application->kind = Expr::Kind::Slice;
                    if (!application->generic_arguments.empty()) {
                        auto &start = application->generic_arguments.front().expression;
                        if (!start) {
                            report("slice bound must be a value expression");
                            return nullptr;
                        }
                        application->children.emplace_back(std::move(start));
                        application->generic_arguments.clear();
                    }
                    if (!at("]")) {
                        auto end = parse_expression();
                        if (!end)
                            return nullptr;
                        application->children.emplace_back(std::move(end));
                    }
                } else if (!application->generic_arguments.empty()) {
                    while (consume(",") && !at("]")) {
                        auto argument = parse_generic_argument();
                        if (!argument)
                            return nullptr;
                        application->generic_arguments.emplace_back(std::move(*argument));
                    }
                }
                if (!expect("]"))
                    return nullptr;
                application->span.end_offset = tokens_[position_ - 1].end_offset;
                expression = std::move(application);
                if (expression->kind == Expr::Kind::Bracket && at("{") && !parsing_condition_) {
                    const auto &base = expression->reference();
                    std::string name;
                    std::optional<std::string> qualifier;
                    if (base.kind == Expr::Kind::Name)
                        name = base.value;
                    else if (base.kind == Expr::Kind::Selector && base.children.size() == 1
                        && base.children.front()->kind == Expr::Kind::Name) {
                        qualifier = base.children.front()->value;
                        name = base.value;
                    }
                    if (!name.empty()) {
                        auto literal = parse_struct_literal(std::move(name), std::move(qualifier));
                        if (!literal)
                            return nullptr;
                        literal->generic_arguments = std::move(expression->generic_arguments);
                        literal->span.begin_offset = expression->span.begin_offset;
                        expression = std::move(literal);
                    }
                }
                continue;
            }
            if (consume(".")) {
                const auto begin = expression->span.begin_offset;
                auto name = take_name(true);
                if (!name.has_value()) {
                    return nullptr;
                }
                auto selector = std::make_shared<Expr>();
                selector->kind = Expr::Kind::Selector;
                selector->value = std::move(*name);
                selector->span
                    = { 0, begin, position_ == 0 ? 0 : tokens_[position_ - 1].end_offset };
                selector->children.push_back(std::move(expression));
                expression = std::move(selector);
                continue;
            }
            if (consume("(")) {
                const auto begin = expression->span.begin_offset;
                auto call = std::make_shared<Expr>();
                call->kind = Expr::Kind::Call;
                call->children.push_back(std::move(expression));
                if (kind == CallKind::CatchPattern) {
                    while (!at(")")) {
                        if (!is_value_name_token(current())) {
                            report("expected identifier, got " + token_description(current()));
                            return nullptr;
                        }
                        auto &binding = call->children.emplace_back(std::make_shared<Expr>());
                        binding->kind = Expr::Kind::Name;
                        binding->value = current().lexeme;
                        binding->span = { 0, current().begin_offset, current().end_offset };
                        ++position_;
                        if (!consume(","))
                            break;
                    }
                } else if (!at(")")) {
                    while (true) {
                        const bool expand = consume("...");
                        auto argument = expand ? std::optional<GenericArgumentSyntax> { }
                                               : parse_generic_argument(")");
                        if (expand) {
                            auto value = parse_expression();
                            if (!value)
                                return nullptr;
                            GenericArgumentSyntax syntax;
                            syntax.span = value->span;
                            syntax.expansion = true;
                            syntax.expression = std::shared_ptr<Expr>(std::move(value));
                            argument = std::move(syntax);
                        }
                        if (!argument)
                            return nullptr;
                        if (argument->expression) {
                            call->children.emplace_back(argument->expression);
                        } else {
                            auto type_argument = std::make_shared<Expr>();
                            type_argument->kind = Expr::Kind::TypeConstructor;
                            type_argument->type_expression = *argument->type;
                            type_argument->span = argument->span;
                            call->children.emplace_back(std::move(type_argument));
                        }
                        call->generic_arguments.emplace_back(std::move(*argument));
                        call->call_argument_expansions.push_back(expand);
                        if (!consume(","))
                            break;
                        if (at(")"))
                            break;
                    }
                }
                if (!expect(")")) {
                    return nullptr;
                }
                call->span = { 0, begin, tokens_[position_ - 1].end_offset };
                if (kind == CallKind::CatchPattern)
                    return call;
                expression = std::move(call);
                continue;
            }
            break;
        }
        return expression;
    }

    [[nodiscard]] bool followed_by_call(
        std::size_t start, std::string_view open, std::string_view close) const
    {
        std::size_t depth = 0;
        for (auto i = start; i + 1 < tokens_.size(); ++i) {
            if (tokens_[i].lexeme == open)
                ++depth;
            else if (tokens_[i].lexeme == close && --depth == 0)
                return tokens_[i + 1].lexeme == "(";
        }
        return false;
    }

    ExprPtr parse_function_literal(const Token &start,
        std::vector<FunctionLiteralParameter> parameters,
        std::optional<TypeExpr> return_type = std::nullopt,
        std::optional<std::vector<TypeExpr>> uses = std::nullopt)
    {
        auto expression = std::make_shared<Expr>();
        expression->kind = Expr::Kind::FunctionLiteral;
        expression->function_parameters = std::move(parameters);
        expression->function_return_type = std::move(return_type);
        expression->function_uses = std::move(uses);
        if (at("{")) {
            auto body = parse_block();
            if (!body)
                return nullptr;
            expression->body = std::move(*body);
        } else {
            // Pipeline and catch suffixes belong to the enclosing
            // expression. Parentheses allow them inside the body.
            expression->function_expression_body = parse_expression(1);
            if (!expression->function_expression_body)
                return nullptr;
        }
        expression->span = span_from(start);
        return expression;
    }

    ExprPtr parse_primary(CallKind kind)
    {
        if (at("c") && lookahead(1).kind == TokenKind::String
            && current().end_offset == lookahead(1).begin_offset) {
            const auto start = current();
            auto expression = std::make_shared<Expr>();
            expression->kind = Expr::Kind::String;
            expression->c_string = true;
            expression->value = lookahead(1).decoded_string;
            position_ += 2;
            expression->span = span_from(start);
            return expression;
        }
        if (at("{")) {
            const auto start = current();
            auto body = parse_block();
            if (!body.has_value())
                return nullptr;
            if (!at("|>") && !at("catch")) {
                report("a standalone block must be followed by `|>` or `catch`");
                return nullptr;
            }
            return parse_block_expression(start, std::move(*body));
        }
        if (at("resume")) {
            const auto start = current();
            consume("resume");
            if (!expect("("))
                return nullptr;
            auto expression = std::make_shared<Expr>();
            expression->kind = Expr::Kind::Resume;
            if (!at(")")) {
                auto argument = parse_expression();
                if (!argument)
                    return nullptr;
                expression->children.push_back(std::move(argument));
            }
            if (!expect(")"))
                return nullptr;
            expression->span = span_from(start);
            return expression;
        }
        if (at(TokenKind::String)) {
            const auto start = current();
            auto expression = std::make_shared<Expr>();
            expression->kind = Expr::Kind::String;
            expression->value = current().decoded_string;
            ++position_;
            expression->span = span_from(start);
            return expression;
        }
        if (at("[")) {
            const auto start = current();
            auto type = parse_type(true);
            if (!type)
                return nullptr;
            const bool literal = type->kind == TypeExpr::Kind::Array && consume("{");
            if (type->omitted_array_length && !literal) {
                report("inferred array length requires an array literal");
                return nullptr;
            }
            auto expression = std::make_shared<Expr>();
            expression->kind = literal ? Expr::Kind::ArrayLiteral : Expr::Kind::TypeConstructor;
            expression->type_expression = std::move(*type);
            if (!literal) {
                expression->span = span_from(start);
                return expression;
            }
            while (!at("}") && !at_end()) {
                auto item = parse_expression();
                if (!item)
                    return nullptr;
                expression->children.push_back(std::move(item));
                if (!consume(","))
                    break;
            }
            if (!expect("}"))
                return nullptr;
            expression->span = span_from(start);
            return expression;
        }
        if (at(TokenKind::Floating)) {
            const auto start = current();
            auto expression = std::make_shared<Expr>();
            expression->kind = Expr::Kind::Floating;
            expression->float_value = BigFloat::parse(current().lexeme);
            if (!expression->float_value)
                report("floating-point literal exceeds constant evaluation resource limits");
            ++position_;
            expression->span = span_from(start);
            return expression;
        }
        if (at(TokenKind::Integer) || at(TokenKind::Character)) {
            const auto start = current();
            auto expression = std::make_shared<Expr>();
            expression->kind = Expr::Kind::Integer;
            expression->value = current().lexeme;
            expression->integer_value = at(TokenKind::Character)
                ? std::optional { BigInt(static_cast<std::int64_t>(current().decoded_character)) }
                : BigInt::parse(current().lexeme);
            if (!expression->integer_value.has_value()) {
                report("invalid integer literal");
                return nullptr;
            }
            ++position_;
            expression->span = span_from(start);
            return expression;
        }
        if (at("true") || at("false")) {
            const auto start = current();
            auto expression = std::make_shared<Expr>();
            expression->kind = Expr::Kind::Boolean;
            expression->value = current().lexeme;
            ++position_;
            expression->span = span_from(start);
            return expression;
        }
        if (at("nil")) {
            const auto start = current();
            auto expression = std::make_shared<Expr>();
            expression->kind = Expr::Kind::Null;
            expression->value = "nil";
            ++position_;
            expression->span = span_from(start);
            return expression;
        }
        if (kind == CallKind::Expression && is_value_name_token(current()) && at_next("=>")) {
            const auto &start = current();
            std::vector<FunctionLiteralParameter> parameters;
            parameters.emplace_back(
                start.lexeme, std::nullopt, SourceSpan { 0, start.begin_offset, start.end_offset });
            position_ += 2;
            return parse_function_literal(start, std::move(parameters));
        }
        if (kind == CallKind::Expression && at("(")) {
            const auto saved = position_;
            const auto errors = diagnostics_.size();
            const auto start = current();
            ++position_;
            std::vector<FunctionLiteralParameter> parameters;
            bool valid = true;
            if (!consume(")")) {
                while (true) {
                    auto name = take_name(true);
                    if (!name) {
                        valid = false;
                        break;
                    }
                    std::optional<TypeExpr> type;
                    if (consume(":")) {
                        type = parse_type();
                        if (!type) {
                            valid = false;
                            break;
                        }
                    }
                    parameters.push_back({ std::move(*name), std::move(type), span_from(start) });
                    if (consume(")"))
                        break;
                    if (!expect(",")) {
                        valid = false;
                        break;
                    }
                }
            }
            std::optional<TypeExpr> return_type;
            std::optional<std::vector<TypeExpr>> uses;
            if (valid && consume(":")) {
                return_type = parse_return_type();
                valid = return_type.has_value();
            }
            if (valid && consume("uses")) {
                uses = parse_effect_set();
                valid = uses.has_value();
            }
            if (valid && consume("=>"))
                return parse_function_literal(
                    start, std::move(parameters), std::move(return_type), std::move(uses));
            diagnostics_.rollback(errors);
            position_ = saved;
        }
        if (at("(") && followed_by_call(position_, "(", ")")) {
            const auto saved = position_;
            const auto errors = diagnostics_.size();
            if (auto type = parse_type(); type && at("(")
                && (type->kind == TypeExpr::Kind::Tuple || type->kind == TypeExpr::Kind::Pointer)) {
                auto expression = std::make_shared<Expr>();
                expression->kind = Expr::Kind::TypeConstructor;
                expression->span = type->span;
                expression->type_expression = std::move(*type);
                return expression;
            }
            diagnostics_.rollback(errors);
            position_ = saved;
        }
        if (consume("(")) {
            const auto start = tokens_[position_ - 1];
            if (consume(")")) {
                auto expression = std::make_shared<Expr>();
                expression->kind = Expr::Kind::TupleLiteral;
                expression->span = span_from(start);
                return expression;
            }
            auto expression = parse_expression();
            if (!expression)
                return nullptr;
            if (consume(",")) {
                auto tuple = std::make_shared<Expr>();
                tuple->kind = Expr::Kind::TupleLiteral;
                tuple->children.push_back(std::move(expression));
                while (!at(")") && !at_end()) {
                    auto child = parse_expression();
                    if (!child)
                        return nullptr;
                    tuple->children.push_back(std::move(child));
                    if (!consume(","))
                        break;
                }
                expression = std::move(tuple);
            }
            if (!expect(")"))
                return nullptr;
            expression->span = { 0, start.begin_offset, tokens_[position_ - 1].end_offset };
            return expression;
        }
        if (is_expression_name_token(current())) {
            const auto start = current();
            auto name = current().lexeme;
            std::optional<std::string> qualifier;
            ++position_;
            const auto starts_struct_literal = [&](std::size_t brace_offset) {
                if (!parsing_condition_)
                    return true;
                if (lookahead(brace_offset + 1).kind == TokenKind::Identifier
                    && lookahead(brace_offset + 2).lexeme == ":")
                    return true;
                if (lookahead(brace_offset + 1).lexeme != "}")
                    return false;
                const auto next = lookahead(brace_offset + 2).lexeme;
                return next == "{" || next == ")" || next == "," || next == "." || next == "["
                    || next == "|>" || find_operator(next, OperatorContext::Binary) != nullptr;
            };
            if (at(".") && lookahead(1).kind == TokenKind::Identifier && lookahead(2).lexeme == "{"
                && starts_struct_literal(2)) {
                consume(".");
                qualifier = std::move(name);
                name = current().lexeme;
                ++position_;
            }
            if (at("{") && starts_struct_literal(0)) {
                auto expression = parse_struct_literal(std::move(name), std::move(qualifier));
                if (expression)
                    expression->span = span_from(start);
                return expression;
            }
            auto expression = std::make_shared<Expr>();
            expression->kind = Expr::Kind::Name;
            expression->value = std::move(name);
            expression->span = span_from(start);
            return expression;
        }
        report("expected expression, got " + token_description(current()));
        return nullptr;
    }

    ExprPtr parse_struct_literal(std::string name, std::optional<std::string> qualifier = { })
    {
        const auto start = current();
        auto expression = std::make_shared<Expr>();
        expression->kind = Expr::Kind::StructLiteral;
        expression->value = std::move(name);
        expression->qualifier = std::move(qualifier);
        if (!expect("{")) {
            return nullptr;
        }
        while (!at("}") && !at_end()) {
            auto field = take_name(true);
            if (!field.has_value() || !expect(":")) {
                return nullptr;
            }
            const bool previous = std::exchange(parsing_condition_, false);
            auto value = parse_expression();
            parsing_condition_ = previous;
            if (!value) {
                return nullptr;
            }
            expression->names.push_back(std::move(*field));
            expression->children.push_back(std::move(value));
            if (!consume(",")) {
                break;
            }
        }
        if (!expect("}")) {
            return nullptr;
        }
        expression->span = span_from(start);
        return expression;
    }
};

} // namespace

ParseResult parse(const std::vector<Token> &tokens)
{
    if (tokens.empty()) {
        return ParseResult { std::nullopt, { { 0, 0, "parser received no tokens" } } };
    }
    return Parser { tokens }.parse();
}

} // namespace ryo::compiler
