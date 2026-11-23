#include <ryo/compiler/debug_dump.hpp>

#include <algorithm>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace ryo::compiler {
namespace {

std::string type_expr_text(const TypeExpr &expression);

std::string span_text(const SourceSpan &span)
{
    std::ostringstream out;
    out << span.file_index << ':' << span.begin_offset << '-' << span.end_offset;
    return out.str();
}

const char *stage_text(MirDumpStage stage)
{
    switch (stage) {
    case MirDumpStage::Initial:
        return "initial";
    case MirDumpStage::Verified:
        return "verified";
    }
    return "unknown";
}

std::string type_text(const MirProgram &program, TypeId type)
{
    if (type >= program.types.size())
        return "<unavailable: unknown type>";
    const auto &expression = program.types[type].expression;
    if (expression.kind == TypeExpr::Kind::Pointer) {
        if (expression.name.empty() && expression.arguments.size() == 1)
            return "*" + type_expr_text(expression.arguments.front());
        std::string result = "*" + expression.name;
        if (!expression.arguments.empty()) {
            result += '[';
            for (std::size_t index = 0; index < expression.arguments.size(); ++index) {
                if (index != 0)
                    result += ", ";
                result += type_expr_text(expression.arguments[index]);
            }
            result += ']';
        }
        return result;
    }
    if (expression.kind == TypeExpr::Kind::Unit)
        return "()";
    if (expression.kind == TypeExpr::Kind::Never)
        return "Never";
    return expression.name;
}

const char *edge_text(MirEdgeKind kind)
{
    switch (kind) {
    case MirEdgeKind::Normal:
        return "normal";
    case MirEdgeKind::True:
        return "true";
    case MirEdgeKind::False:
        return "false";
    case MirEdgeKind::Variant:
        return "variant";
    case MirEdgeKind::LoopBack:
    case MirEdgeKind::Break:
    case MirEdgeKind::Continue:
        return "loop-control";
    case MirEdgeKind::Return:
        return "return";
    case MirEdgeKind::Abort:
        return "runtime-fatal";
    }
    return "unknown";
}

const char *opcode_text(MirOpcode opcode)
{
    switch (opcode) {
    case MirOpcode::Constant:
        return "constant";
    case MirOpcode::Read:
        return "read";
    case MirOpcode::Initialize:
        return "initialize";
    case MirOpcode::Assign:
        return "assign";
    case MirOpcode::ReadField:
        return "read-field";
    case MirOpcode::WriteField:
        return "write-field";
    case MirOpcode::AddressOf:
        return "address-of";
    case MirOpcode::PointerRead:
        return "pointer-read";
    case MirOpcode::PointerWrite:
        return "pointer-write";
    case MirOpcode::TypeSize:
        return "type-size";
    case MirOpcode::TypeAlignment:
        return "type-alignment";
    case MirOpcode::ConstructStruct:
        return "construct-struct";
    case MirOpcode::ConstructEnum:
        return "construct-enum";
    case MirOpcode::TestEnumTag:
        return "test-enum-tag";
    case MirOpcode::Call:
        return "call";
    case MirOpcode::Perform:
        return "perform";
    case MirOpcode::HandleBegin:
        return "handle-begin";
    case MirOpcode::HandleEnd:
        return "handle-end";
    case MirOpcode::Resume:
        return "resume";
    case MirOpcode::Print:
        return "print";
    case MirOpcode::Unary:
        return "unary";
    case MirOpcode::Binary:
        return "binary";
    case MirOpcode::Convert:
        return "convert";
    case MirOpcode::SliceConstruct:
        return "slice-construct";
    }
    return "unknown";
}

const char *terminator_text(MirTerminatorKind kind)
{
    switch (kind) {
    case MirTerminatorKind::Branch:
        return "branch";
    case MirTerminatorKind::ConditionalBranch:
        return "conditional-branch";
    case MirTerminatorKind::Switch:
        return "switch";
    case MirTerminatorKind::Panic:
        return "panic";
    case MirTerminatorKind::Return:
        return "return";
    case MirTerminatorKind::Abort:
        return "abort";
    case MirTerminatorKind::Unreachable:
        return "unreachable";
    }
    return "unknown";
}

std::string slot_text(const MirSlot &slot)
{
    std::ostringstream out;
    out << "root#" << slot.root_declaration;
    for (const auto &projection : slot.projections) {
        out << (projection.kind == LocationProjection::Kind::Field         ? ".field#"
                : projection.kind == LocationProjection::Kind::EnumPayload ? ".payload#"
                : projection.kind == LocationProjection::Kind::Index       ? "[index]"
                                                                           : ".deref#")
            << (projection.kind == LocationProjection::Kind::Index ? 0 : projection.declaration);
    }
    return out.str();
}

std::string type_expr_text(const TypeExpr &expression)
{
    if (expression.kind == TypeExpr::Kind::Slice) {
        return expression.arguments.empty() ? "[]<?>"
                                            : "[]" + type_expr_text(expression.arguments.front());
    }
    if (expression.kind == TypeExpr::Kind::Pointer
        && expression.name.empty() && expression.arguments.size() == 1) {
        return "*" + type_expr_text(expression.arguments.front());
    }
    std::string result;
    switch (expression.kind) {
    case TypeExpr::Kind::Pointer:
        result = "*";
        break;
    case TypeExpr::Kind::Slice:
        result = "[]";
        break;
    case TypeExpr::Kind::Unit:
        return "()";
    case TypeExpr::Kind::Never:
        return "Never";
    case TypeExpr::Kind::Named:
        break;
    }
    result += expression.name;
    if (!expression.arguments.empty()) {
        result += '[';
        for (std::size_t index = 0; index < expression.arguments.size(); ++index) {
            if (index != 0)
                result += ", ";
            result += type_expr_text(expression.arguments[index]);
        }
        result += ']';
    }
    return result;
}

std::string typed_type_text(const HIRProgram &program, TypeId type)
{
    return type < program.types.size() ? type_expr_text(program.types[type].expression) : "<unknown>";
}

const char *statement_kind_text(HIRStatementKind kind)
{
    switch (kind) {
    case HIRStatementKind::Local:
        return "Local";
    case HIRStatementKind::Assignment:
        return "Assignment";
    case HIRStatementKind::Expression:
        return "Expression";
    case HIRStatementKind::If:
        return "If";
    case HIRStatementKind::While:
        return "While";
    case HIRStatementKind::Switch:
        return "Switch";
    case HIRStatementKind::Break:
        return "Break";
    case HIRStatementKind::Continue:
        return "Continue";
    case HIRStatementKind::Return:
        return "Return";
    }
    return "Unknown";
}

std::string hir_pseudo_expression(const HIRProgram &program, NodeId id)
{
    if (id >= program.expressions.size())
        return "<invalid>";
    const auto &expression = program.expressions[id];
    const auto child = [&](NodeId child_id) { return hir_pseudo_expression(program, child_id); };
    const auto operand = [&]() { return expression.operand.has_value()
                                     ? child(*expression.operand)
                                     : "<missing>"; };
    switch (expression.kind) {
    case HIRExpressionKind::Integer:
    case HIRExpressionKind::String:
    case HIRExpressionKind::Boolean:
        return expression.literal;
    case HIRExpressionKind::Null:
        return "nil";
    case HIRExpressionKind::Unit:
        return "()";
    case HIRExpressionKind::Read: {
        if (!expression.declaration.has_value())
            return "<read>";
        const auto found = std::find_if(program.declarations.begin(), program.declarations.end(),
            [&](const HIRDeclaration &declaration) {
                return declaration.id == *expression.declaration;
            });
        return found == program.declarations.end() ? "<read>" : found->name;
    }
    case HIRExpressionKind::ConstructStruct: {
        std::string result = typed_type_text(program, expression.type) + "{";
        for (std::size_t index = 0; index < expression.field_values.size(); ++index) {
            if (index != 0)
                result += ", ";
            result += "field#" + std::to_string(expression.field_values[index].first)
                + ": " + child(expression.field_values[index].second);
        }
        return result + "}";
    }
    case HIRExpressionKind::ConstructEnum:
        return "variant#" + std::to_string(expression.variant.value_or(0));
    case HIRExpressionKind::Call: {
        std::string target = "<call>";
        if (expression.resolved_call.has_value()) {
            const auto found = std::find_if(program.functions.begin(), program.functions.end(),
                [&](const HIRFunction &item) { return item.id == expression.resolved_call->function; });
            if (found != program.functions.end())
                target = found->name;
        }
        std::string result = target + "(";
        for (std::size_t index = 0; index < expression.arguments.size(); ++index) {
            if (index != 0)
                result += ", ";
            result += child(expression.arguments[index].value);
        }
        return result + ")";
    }
    case HIRExpressionKind::Perform:
        return "perform " + expression.effect_operation.value_or("<missing>");
    case HIRExpressionKind::Handle:
        return "handle <body>";
    case HIRExpressionKind::Resume:
        return "resume(" + (expression.operand.has_value() ? operand() : "") + ")";
    case HIRExpressionKind::Convert:
        return typed_type_text(program, expression.type) + "(" + operand() + ")";
    case HIRExpressionKind::SliceConstruct:
        return typed_type_text(program, expression.type) + "(<pointer>, <length>)";
    case HIRExpressionKind::TypeSize:
        return "sizeof(T)";
    case HIRExpressionKind::TypeAlignment:
        return "alignof(T)";
    case HIRExpressionKind::AddressOf:
        return "&" + operand();
    case HIRExpressionKind::Dereference:
        return "(*" + operand() + ")";
    case HIRExpressionKind::Index:
        return operand() + "[" + (expression.index.has_value() ? child(*expression.index) : "<missing>") + "]";
    case HIRExpressionKind::Unary:
        return expression.operation + operand();
    case HIRExpressionKind::Binary:
        return "(" + (expression.left.has_value() ? child(*expression.left) : "<missing>")
            + " " + expression.operation + " "
            + (expression.right.has_value() ? child(*expression.right) : "<missing>") + ")";
    case HIRExpressionKind::Panic:
        return "panic()";
    case HIRExpressionKind::Print:
        return "print(" + operand() + ")";
    }
    return "<unknown>";
}

void dump_hir_expression(std::ostringstream &out, const HIRProgram &program,
    NodeId id, const std::string &indent, std::unordered_set<NodeId> &visited)
{
    if (id >= program.expressions.size() || !visited.insert(id).second)
        return;
    const auto &expression = program.expressions[id];
    out << indent << hir_pseudo_expression(program, id);
    out << '\n';
    if (expression.operand.has_value())
        dump_hir_expression(out, program, *expression.operand, indent + "  ", visited);
    if (expression.index.has_value())
        dump_hir_expression(out, program, *expression.index, indent + "  ", visited);
    if (expression.left.has_value())
        dump_hir_expression(out, program, *expression.left, indent + "  ", visited);
    if (expression.right.has_value())
        dump_hir_expression(out, program, *expression.right, indent + "  ", visited);
    if (expression.receiver.has_value())
        dump_hir_expression(out, program, *expression.receiver, indent + "  ", visited);
    for (const auto &argument : expression.arguments)
        dump_hir_expression(out, program, argument.value, indent + "  ", visited);
    for (const auto &field : expression.field_values)
        dump_hir_expression(out, program, field.second, indent + "  ", visited);
}

void dump_hir_statements(std::ostringstream &out, const HIRProgram &program,
    const std::vector<NodeId> &statements, const std::string &indent)
{
    for (const auto statement_id : statements) {
        if (statement_id >= program.statements.size())
            continue;
        const auto &statement = program.statements[statement_id];
        out << indent;
        if (statement.kind == HIRStatementKind::Local)
            out << statement.name << ": "
                << typed_type_text(program, statement.binding->type) << " = ";
        else if (statement.kind == HIRStatementKind::Assignment)
            out << "assign ";
        else if (statement.kind == HIRStatementKind::Return)
            out << "return ";
        else if (statement.kind == HIRStatementKind::Break)
            out << "break";
        else if (statement.kind == HIRStatementKind::Continue)
            out << "continue";
        else if (statement.kind == HIRStatementKind::Expression) {
        } else
            out << statement_kind_text(statement.kind) << " ";
        if (statement.binding.has_value()) {
            out << " binds=#" << statement.binding->declaration << '(' << statement.binding->name
                << ": " << typed_type_text(program, statement.binding->type) << ')';
        }
        out << '\n';
        std::unordered_set<NodeId> visited;
        if (statement.expression.has_value()) {
            if (statement.kind == HIRStatementKind::Local || statement.kind == HIRStatementKind::Return
                || statement.kind == HIRStatementKind::Expression) {
                out << indent << "  " << hir_pseudo_expression(program, *statement.expression);
                out << '\n';
            } else {
                dump_hir_expression(out, program, *statement.expression, indent + "  ", visited);
            }
        }
        if (statement.second_expression.has_value()) {
            out << indent << "  = " << hir_pseudo_expression(program, *statement.second_expression) << '\n';
        }
        if (!statement.body.empty()) {
            out << indent << "  body:\n";
            dump_hir_statements(out, program, statement.body, indent + "    ");
        }
        if (!statement.else_body.empty()) {
            out << indent << "  else:\n";
            dump_hir_statements(out, program, statement.else_body, indent + "    ");
        }
        for (const auto &clause : statement.cases) {
            out << indent << "  case variant#" << clause.variant;
            if (clause.binding.has_value()) {
                out << " binds=#" << clause.binding->declaration << '(' << clause.binding->name
                    << ": " << typed_type_text(program, clause.binding->type) << ')';
            } else if (clause.discard_payload) {
                out << " discards-payload";
            }
            out << ":\n";
            dump_hir_statements(out, program, clause.body, indent + "    ");
        }
    }
}

} // namespace

std::string dump_hir(const HIRProgram &program)
{
    std::ostringstream out;
    for (const auto &type : program.types) {
        if (type.span.begin_offset == 0 && type.span.end_offset == 0)
            continue;
        out << "type " << type.expression.name;
        if (!type.parameters.empty()) {
            out << "[";
            for (std::size_t index = 0; index < type.parameters.size(); ++index) {
                if (index != 0)
                    out << ", ";
                out << type.parameters[index];
            }
            out << "]";
        }
        if (type.declaration_kind == TypeDecl::Kind::Alias
            || type.declaration_kind == TypeDecl::Kind::NewType) {
            out << (type.declaration_kind == TypeDecl::Kind::Alias ? " = " : " ");
            if (type.underlying.has_value())
                out << typed_type_text(program, *type.underlying);
            out << "\n\n";
            continue;
        }
        if (type.declaration_kind == TypeDecl::Kind::Interface) {
            out << " interface {\n";
            for (const auto &method : type.interface_methods) {
                out << "  " << method.name << "(";
                for (std::size_t index = 0; index < method.parameter_types.size(); ++index) {
                    if (index != 0)
                        out << ", ";
                    out << typed_type_text(program, method.parameter_types[index]);
                }
                out << ")";
                if (method.return_type.has_value())
                    out << " " << typed_type_text(program, *method.return_type);
                out << ";\n";
            }
            out << "}\n\n";
            continue;
        }
        out << (type.declaration_kind == TypeDecl::Kind::Enum ? " enum {\n" : " struct {\n");
        for (const auto &field : type.fields) {
            out << "  " << field.name << ": " << typed_type_text(program, field.type) << ";\n";
        }
        for (const auto &variant : type.variants) {
            out << "  " << variant.name;
            if (variant.payload.has_value())
                out << "(" << typed_type_text(program, *variant.payload) << ")";
            out << ";\n";
        }
        out << "}\n\n";
    }
    for (const auto &function : program.functions) {
        out << "func ";
        if (function.receiver.has_value()) {
            out << "(" << function.receiver->name << ": "
                << typed_type_text(program, function.receiver->type) << ") ";
        }
        out << function.name << "(";
        for (std::size_t index = 0; index < function.parameters.size(); ++index) {
            if (index != 0)
                out << ", ";
            const auto &parameter = function.parameters[index];
            out << parameter.name << ": " << typed_type_text(program, parameter.type);
        }
        out << ")";
        if (function.return_type < program.types.size()
            && program.types[function.return_type].expression.kind != TypeExpr::Kind::Unit) {
            out << " " << typed_type_text(program, function.return_type);
        }
        out << " {\n";
        dump_hir_statements(out, program, function.body, "  ");
        out << "}\n\n";
    }
    return out.str();
}

std::string dump_mir(const MirProgram &program, MirDumpStage stage,
    std::optional<FunctionId> selected_function)
{
    std::ostringstream out;
    out << "Ryo MIR stage=" << stage_text(stage) << "\n";
    for (const auto &function : program.functions) {
        if (selected_function.has_value() && function.id != *selected_function)
            continue;
        out << "function#" << function.id << " return=" << type_text(program, function.return_type);
        if (!function.effect_bounds.empty()) {
            out << " uses=[";
            for (std::size_t index = 0; index < function.effect_bounds.size(); ++index) {
                if (index != 0)
                    out << ", ";
                out << type_text(program, function.effect_bounds[index]);
            }
            out << "]";
        }
        out << "\n";
        std::unordered_map<BlockId, std::vector<EdgeId>> predecessors;
        for (const auto &block : function.blocks) {
            if (!block.terminator.has_value())
                continue;
            for (const auto &edge : block.terminator->successors)
                predecessors[edge.target].push_back(edge.id);
        }
        for (const auto &slot : function.slots) {
            out << "  slot#" << slot.id << ' ' << slot_text(slot) << " type="
                << type_text(program, slot.type) << " span=" << span_text(slot.span) << "\n";
        }
        for (const auto &block : function.blocks) {
            out << "  block#" << block.id << " preds=";
            const auto found = predecessors.find(block.id);
            if (found == predecessors.end())
                out << '-';
            else
                for (const auto edge : found->second)
                    out << edge << ',';
            out << " span=" << span_text(block.span) << "\n";
            for (const auto &instruction : block.instructions) {
                out << "    ins#" << instruction.id << " " << opcode_text(instruction.opcode)
                    << " type=" << type_text(program, instruction.type);
                if (!instruction.operands.empty()) {
                    out << " operands=";
                    for (std::size_t index = 0; index < instruction.operands.size(); ++index) {
                        if (index != 0)
                            out << ',';
                        out << '%' << instruction.operands[index];
                    }
                }
                if (!instruction.slots.empty()) {
                    out << " slots=";
                    for (std::size_t index = 0; index < instruction.slots.size(); ++index) {
                        if (index != 0)
                            out << ',';
                        out << '#' << instruction.slots[index];
                    }
                }
                if (instruction.destination.has_value())
                    out << " dest=#" << *instruction.destination;
                if (instruction.opcode == MirOpcode::Perform) {
                    if (instruction.static_handler.has_value())
                        out << " static-handler=#" << *instruction.static_handler;
                    if (instruction.static_native_implementation.has_value())
                        out << " native="
                            << instruction.static_native_implementation->symbol;
                }
                if (instruction.opcode == MirOpcode::HandleBegin) {
                    out << " handlers=" << instruction.handler_bindings.size();
                    for (const auto &binding : instruction.handler_bindings)
                        out << " entry#" << binding.entry << " effect#" << binding.effect_type
                            << ":" << binding.operations.size();
                    for (const auto &binding : instruction.handler_bindings)
                        for (const auto &operation : binding.operations)
                            out << " " << operation.name
                                << (operation.native_implementation.has_value() ? "[native]" : "");
                }
                if (instruction.opcode == MirOpcode::Perform && instruction.effect_type.has_value())
                    out << " effect#" << *instruction.effect_type << "."
                        << instruction.effect_operation.value_or("<missing>");
                out << " span=" << span_text(instruction.span) << "\n";
            }
            if (!block.terminator.has_value()) {
                out << "    <unavailable: terminator>\n";
                continue;
            }
            out << "    terminator=" << terminator_text(block.terminator->kind)
                << " span=" << span_text(block.terminator->span) << "\n";
            for (const auto &edge : block.terminator->successors) {
                out << "      edge#" << edge.id << " kind=" << edge_text(edge.kind)
                    << " target=#" << edge.target << " span=" << span_text(edge.span);
                out << "\n";
            }
        }
        if (!function.pointer_facts.empty())
            out << "  pointers:\n";
        for (const auto &fact : function.pointer_facts)
            out << "    value=%" << fact.value << " proven=" << (fact.proven ? "true" : "false") << "\n";
        for (const auto &point : function.continuation_points) {
            out << "  continuation ins#" << point.instruction << " resume=#"
                << point.resume_block << " effects=[";
            for (std::size_t index = 0; index < point.effects.size(); ++index) {
                if (index != 0)
                    out << ", ";
                out << type_text(program, point.effects[index]);
            }
            out << "] live=[";
            for (std::size_t index = 0; index < point.live_values.size(); ++index) {
                if (index != 0)
                    out << ", ";
                out << '%' << point.live_values[index];
            }
            out << "] frame-types=[";
            for (std::size_t index = 0; index < point.frame_types.size(); ++index) {
                if (index != 0)
                    out << ", ";
                out << type_text(program, point.frame_types[index]);
            }
            out << "] slots=[";
            for (std::size_t index = 0; index < point.live_slots.size(); ++index) {
                if (index != 0)
                    out << ", ";
                out << '#' << point.live_slots[index];
            }
            out << "]\n";
        }
    }
    return out.str();
}

} // namespace ryo::compiler
