#include <ryo/compiler/debug_dump.hpp>

#include <algorithm>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace ryo::compiler {
namespace {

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
    case MirOpcode::CallerLocation:
        return "caller-location";
    case MirOpcode::ErrorTraceStart:
        return "error-trace-start";
    case MirOpcode::ErrorTracePrint:
        return "error-trace-output";
    case MirOpcode::ErrorTraceClear:
        return "error-trace-clear";
    case MirOpcode::CleanupEnter:
        return "CleanupEnter";
    case MirOpcode::CleanupTest:
        return "CleanupTest";
    case MirOpcode::Constant:
        return "constant";
    case MirOpcode::Null:
        return "nil";
    case MirOpcode::Read:
        return "read";
    case MirOpcode::Initialize:
        return "initialize";
    case MirOpcode::Assign:
        return "assign";
    case MirOpcode::AddressOf:
        return "address-of";
    case MirOpcode::TypeSize:
        return "type-size";
    case MirOpcode::TypeAlignment:
        return "type-alignment";
    case MirOpcode::ConstructTuple:
        return "construct-tuple";
    case MirOpcode::ConstructStruct:
        return "construct-struct";
    case MirOpcode::ConstructArray:
        return "construct-array";
    case MirOpcode::ConstructEnum:
        return "construct-enum";
    case MirOpcode::FunctionAddress:
        return "function-address";
    case MirOpcode::IndirectCall:
        return "indirect-call";
    case MirOpcode::Call:
        return "call";
    case MirOpcode::Perform:
        return "perform";
    case MirOpcode::Catch:
        return "catch";
    case MirOpcode::HandleBegin:
        return "handle-begin";
    case MirOpcode::HandleEnd:
        return "handle-end";
    case MirOpcode::Resume:
        return "resume";
    case MirOpcode::DiagnosticFormat:
        return "diagnostic-format";
    case MirOpcode::Unary:
        return "unary";
    case MirOpcode::Binary:
        return "binary";
    case MirOpcode::Convert:
        return "convert";
    case MirOpcode::AlignCast:
        return "align-cast";
    case MirOpcode::ArrayToSlice:
        return "array-to-slice";
    case MirOpcode::SliceRange:
        return "slice-range";
    case MirOpcode::SliceConstruct:
        return "slice-construct";
    case MirOpcode::PropertyProjection:
        return "property-projection";
    }
    return "unknown";
}

const char *property_projection_text(HIRPropertyProjection projection)
{
    switch (projection) {
    case HIRPropertyProjection::ArrayLength:
        return "array.len";
    case HIRPropertyProjection::SliceLength:
        return "slice.len";
    case HIRPropertyProjection::SlicePointer:
        return "slice.ptr";
    }
    return "unknown-property";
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
    case MirTerminatorKind::Unwind:
        return "Unwind";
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
    if (slot.root_kind == LocationRootKind::Indirect && slot.pointer_value.has_value())
        out << "indirect(%" << *slot.pointer_value << ")";
    else
        out << (slot.root_kind == LocationRootKind::Global ? "global#" : "root#")
            << slot.root_declaration;
    for (const auto &projection : slot.projections) {
        if (projection.kind == LocationProjection::Kind::Index) {
            out << "[";
            if (projection.index.has_value())
                out << '%' << *projection.index;
            else
                out << "<missing>";
            out << "]";
            continue;
        }
        out << (projection.kind == LocationProjection::Kind::Field          ? ".field#"
                : projection.kind == LocationProjection::Kind::TupleElement ? ".tuple#"
                                                                            : ".payload#")
            << projection.declaration;
    }
    return out.str();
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
    case HIRStatementKind::CompileTimeExpansion:
        return "CompileTimeExpansion";
    case HIRStatementKind::Switch:
        return "Switch";
    case HIRStatementKind::Break:
        return "Break";
    case HIRStatementKind::Continue:
        return "Continue";
    case HIRStatementKind::Block:
        return "Block";
    case HIRStatementKind::Defer:
        return "Defer";
    case HIRStatementKind::Return:
        return "Return";
    case HIRStatementKind::Complete:
        return "Complete";
    }
    return "Unknown";
}

std::string quote_bytes(std::string_view bytes)
{
    constexpr std::string_view hex = "0123456789abcdef";
    std::string result = "\"";
    for (const unsigned char byte : bytes) {
        switch (byte) {
        case '"':
            result += "\\\"";
            break;
        case '\\':
            result += "\\\\";
            break;
        case '\n':
            result += "\\n";
            break;
        case '\r':
            result += "\\r";
            break;
        case '\t':
            result += "\\t";
            break;
        case 0:
            result += "\\0";
            break;
        default:
            if (byte >= 32 && byte <= 126) {
                result += static_cast<char>(byte);
            } else {
                result += "\\x";
                result += hex[byte >> 4];
                result += hex[byte & 15];
            }
        }
    }
    return result + '"';
}

std::string hir_pseudo_expression(const HIRProgram &program, NodeId id)
{
    if (id >= program.expressions.size())
        return "<invalid>";
    const auto &expression = program.expressions[id];
    const auto child = [&](NodeId child_id) { return hir_pseudo_expression(program, child_id); };
    const auto operand = [&]() {
        return expression.operand.has_value() ? child(*expression.operand) : "<missing>";
    };
    switch (expression.kind) {
    case HIRExpressionKind::FunctionAddress:
        return "function-address";
    case HIRExpressionKind::IndirectCall:
        return "indirect-call";
    case HIRExpressionKind::Constant:
        return "constant";
    case HIRExpressionKind::Integer:
        return expression.integer_value.has_value() ? expression.integer_value->decimal()
                                                    : "<invalid integer>";
    case HIRExpressionKind::Bytes:
        return quote_bytes(expression.literal);
    case HIRExpressionKind::Boolean:
        return expression.literal;
    case HIRExpressionKind::Null:
        return "nil";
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
        std::string result = program.types.display(expression.type) + "{";
        for (std::size_t index = 0; index < expression.field_values.size(); ++index) {
            if (index != 0)
                result += ", ";
            result += "field#" + std::to_string(expression.field_values[index].first) + ": "
                + child(expression.field_values[index].second);
        }
        return result + "}";
    }
    case HIRExpressionKind::ConstructTuple:
    case HIRExpressionKind::ConstructArray: {
        std::string result = program.types.display(expression.type) + "{";
        for (std::size_t index = 0; index < expression.arguments.size(); ++index) {
            if (index != 0)
                result += ", ";
            result += child(expression.arguments[index].value);
        }
        return result + "}";
    }
    case HIRExpressionKind::ArrayToSlice:
        return "array-to-slice(" + operand() + ")";
    case HIRExpressionKind::PropertyProjection:
        if (!expression.property_projection)
            return "<property-projection missing-kind>";
        return std::string(property_projection_text(*expression.property_projection)) + "("
            + operand() + ")";
    case HIRExpressionKind::ConstructEnum:
        return "variant#" + std::to_string(expression.variant.value_or(0));
    case HIRExpressionKind::Call: {
        std::string target = "<call>";
        if (expression.resolved_call
            && expression.resolved_call->kind == HIRCallTarget::Kind::Interface) {
            const auto &requirement = expression.resolved_call->interface_call;
            if (requirement && requirement->valid_dispatch(program.types)) {
                if (auto *method = std::get_if<InterfaceMethodCall>(&requirement->dispatch))
                    target = program.types.records[method->owner.interface]
                                 .interface_methods[method->method]
                                 .name;
                else
                    target = "eq";
            }
        } else if (expression.resolved_call) {
            const auto found = std::find_if(
                program.functions.begin(), program.functions.end(), [&](const HIRFunction &item) {
                    return item.id == expression.resolved_call->function;
                });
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
    case HIRExpressionKind::Block:
        return "<block>";
    case HIRExpressionKind::Catch:
        return "catch <body>";
    case HIRExpressionKind::Handle:
        return "handle <body>";
    case HIRExpressionKind::Resume:
        return "resume(" + (expression.operand.has_value() ? operand() : "") + ")";
    case HIRExpressionKind::Convert:
        return program.types.display(expression.type) + "(" + operand() + ")";
    case HIRExpressionKind::AlignCast:
        return "align_cast(" + operand() + ")";
    case HIRExpressionKind::SliceRange:
        return operand() + "[" + child(*expression.left) + ".."
            + (expression.right ? child(*expression.right) : "") + "]";
    case HIRExpressionKind::SliceConstruct:
        return program.types.display(expression.type) + "(<pointer>, <length>)";
    case HIRExpressionKind::TypeSize:
        return "sizeof(T)";
    case HIRExpressionKind::TypeAlignment:
        return "alignof(T)";
    case HIRExpressionKind::AddressOf:
        return "&" + operand();
    case HIRExpressionKind::Dereference:
        return "(*" + operand() + ")";
    case HIRExpressionKind::Index:
        return operand() + "["
            + (expression.tuple_index              ? std::to_string(*expression.tuple_index)
                    : expression.index.has_value() ? child(*expression.index)
                                                   : "<missing>")
            + "]";
    case HIRExpressionKind::Unary:
        return std::string(scalar_operator_spelling(expression.scalar_operator)) + operand();
    case HIRExpressionKind::Binary:
        return "(" + (expression.left.has_value() ? child(*expression.left) : "<missing>") + " "
            + std::string(scalar_operator_spelling(expression.scalar_operator)) + " "
            + (expression.right.has_value() ? child(*expression.right) : "<missing>") + ")";
    case HIRExpressionKind::Panic:
        return "panic()";
    }
    return "<unknown>";
}

void dump_hir_expression(std::ostringstream &out, const HIRProgram &program, NodeId id,
    const std::string &indent, std::unordered_set<NodeId> &visited)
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
            out << statement.name << ": " << program.types.display(statement.binding->type)
                << (statement.expression.has_value() ? " = " : " (uninitialized)");
        else if (statement.kind == HIRStatementKind::Assignment)
            out << "assign ";
        else if (statement.kind == HIRStatementKind::Return)
            out << "return ";
        else if (statement.kind == HIRStatementKind::Complete)
            out << "complete ";
        else if (statement.kind == HIRStatementKind::Break)
            out << "break";
        else if (statement.kind == HIRStatementKind::Continue)
            out << "continue";
        else if (statement.kind == HIRStatementKind::Expression) {
        } else
            out << statement_kind_text(statement.kind) << " ";
        if (statement.binding.has_value()) {
            out << " binds=#" << statement.binding->declaration << '(' << statement.binding->name
                << ": " << program.types.display(statement.binding->type) << ')';
        }
        if (statement.expansion_input)
            out << " input=#" << statement.expansion_input->declaration << "(tuple)";
        out << '\n';
        std::unordered_set<NodeId> visited;
        if (statement.expression.has_value()) {
            if (statement.kind == HIRStatementKind::Local
                || statement.kind == HIRStatementKind::Defer
                || statement.kind == HIRStatementKind::Return
                || statement.kind == HIRStatementKind::Complete
                || statement.kind == HIRStatementKind::Expression) {
                out << indent << "  " << hir_pseudo_expression(program, *statement.expression);
                out << '\n';
            } else {
                dump_hir_expression(out, program, *statement.expression, indent + "  ", visited);
            }
        }
        if (statement.second_expression.has_value()) {
            out << indent << "  = " << hir_pseudo_expression(program, *statement.second_expression)
                << '\n';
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
                    << ": " << program.types.display(clause.binding->type) << ')';
            } else if (clause.discard_payload) {
                out << " discards-payload";
            }
            out << ":\n";
            dump_hir_statements(out, program, clause.body, indent + "    ");
        }
        for (std::size_t index = 0; index < statement.expansion.size(); ++index) {
            const auto &iteration = statement.expansion[index];
            out << indent << "  iteration " << index;
            if (iteration.item)
                out << " binds=#" << iteration.item->declaration << '(' << iteration.item->name
                    << ": " << program.types.display(iteration.item->type) << ')';
            out << ":\n";
            dump_hir_statements(out, program, iteration.body, indent + "    ");
        }
    }
}

} // namespace

std::string dump_hir(const HIRProgram &program)
{
    std::ostringstream out;
    for (const auto &type : program.types.records) {
        if (type.span.begin_offset == 0 && type.span.end_offset == 0)
            continue;
        out << "type " << type.name;
        if (!type.parameters.empty()) {
            out << "[";
            for (std::size_t index = 0; index < type.parameters.size(); ++index) {
                if (index != 0)
                    out << ", ";
                out << type.parameters[index].symbol;
            }
            out << "]";
        }
        if (type.is_newtype()) {
            out << "(";
            for (std::size_t i = 0; i < type.fields.size(); ++i) {
                const auto &field = type.fields[i];
                if (i)
                    out << ", ";
                if (!field.is_private)
                    out << "pub ";
                out << program.types.display(field.type);
                if (field.declared_alignment)
                    out << " align(" << *field.declared_alignment << ")";
            }
            out << ")";
            if (type.declared_alignment)
                out << " align(" << *type.declared_alignment << ")";
            out << " struct {}\n\n";
            continue;
        }
        if (type.declaration_kind == TypeDecl::Kind::Alias) {
            out << " = ";
            if (type.underlying.has_value())
                out << program.types.display(*type.underlying);
            out << "\n\n";
            continue;
        }
        if (type.declaration_kind == TypeDecl::Kind::Unknown) {
            out << " unknown;\n\n";
            continue;
        }
        if (type.declaration_kind == TypeDecl::Kind::Interface) {
            out << " interface {\n";
            for (const auto &method : type.interface_methods) {
                out << "  " << method.name << "(";
                for (std::size_t index = 0; index < method.parameter_types.size(); ++index) {
                    if (index != 0)
                        out << ", ";
                    out << program.types.display(method.parameter_types[index]);
                }
                out << ")";
                if (method.return_type.has_value())
                    out << " " << program.types.display(*method.return_type);
                if (!method.uses_bounds.empty()) {
                    out << " uses {";
                    for (std::size_t index = 0; index < method.uses_bounds.size(); ++index) {
                        if (index != 0)
                            out << ", ";
                        out << program.types.display(method.uses_bounds[index]);
                    }
                    out << "}";
                }
                out << ";\n";
            }
            out << "}\n\n";
            continue;
        }
        out << (type.declaration_kind == TypeDecl::Kind::Enum ? " enum {\n" : " struct {\n");
        for (const auto &field : type.fields) {
            out << "  " << field.name << ": " << program.types.display(field.type) << ";\n";
        }
        for (const auto &variant : type.variants) {
            out << "  " << variant.name;
            if (variant.payload.has_value())
                out << "(" << program.types.display(*variant.payload) << ")";
            out << ";\n";
        }
        out << "}\n\n";
    }
    for (const auto &function : program.functions) {
        out << "func ";
        if (function.receiver.has_value()) {
            out << "(" << function.receiver->name << ": "
                << program.types.display(function.receiver->type) << ") ";
        }
        out << function.name << "(";
        for (std::size_t index = 0; index < function.parameters.size(); ++index) {
            if (index != 0)
                out << ", ";
            const auto &parameter = function.parameters[index];
            out << parameter.name << ": " << program.types.display(parameter.type);
        }
        out << ")";
        if (function.return_type < program.types.records.size()
            && !is_unit_type(program.types.records[function.return_type])) {
            out << " " << program.types.display(function.return_type);
        }
        out << " {\n";
        dump_hir_statements(out, program, function.body, "  ");
        out << "}\n\n";
    }
    return out.str();
}

std::string dump_mir(const MirProgram &program, MirDumpStage stage,
    std::optional<FunctionId> selected_function, std::optional<std::string_view> failed_phase)
{
    std::ostringstream out;
    if (failed_phase.has_value())
        out << "Ryo MIR stage=failed phase=" << *failed_phase << " status=unverified\n";
    else
        out << "Ryo MIR stage=" << stage_text(stage) << "\n";
    for (const auto &function : program.functions) {
        if (selected_function.has_value() && function.id != *selected_function)
            continue;
        out << "function#" << function.id
            << " return=" << program.types.display(function.return_type);
        if (!function.effect_bounds.empty()) {
            out << " uses={";
            for (std::size_t index = 0; index < function.effect_bounds.size(); ++index) {
                if (index != 0)
                    out << ", ";
                out << program.types.display(function.effect_bounds[index]);
            }
            out << "}";
        }
        out << "\n";
        std::unordered_map<BlockId, std::vector<EdgeId>> predecessors;
        for (const auto &block : function.blocks) {
            if (!block.terminator.has_value())
                continue;
            for (const auto &edge : block.terminator->successors)
                predecessors[edge.target].push_back(edge.id);
        }
        for (const auto &scope : function.scopes) {
            out << "  scope#" << scope.id << " parent=";
            if (scope.parent.has_value())
                out << '#' << *scope.parent;
            else
                out << "-";
            out << '\n';
        }
        for (const auto &slot : function.slots) {
            out << "  slot#" << slot.id << ' ' << slot_text(slot)
                << " type=" << program.types.display(slot.type) << " scope=#" << slot.scope
                << (slot.lifetime ? " lifetime=#" + std::to_string(*slot.lifetime) : "")
                << " span=" << span_text(slot.span) << "\n";
        }
        for (const auto &cleanup : function.cleanups) {
            out << "  cleanup slot=#" << cleanup.pending << " scope=#" << cleanup.scope;
            for (const auto action : cleanup.actions)
                out << " action=#" << action;
            if (cleanup.panic)
                out << " panic";
            out << '\n';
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
                    << " type=" << program.types.display(instruction.type);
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
                if (instruction.closure_value.has_value())
                    out << " closure-value=%" << *instruction.closure_value;
                if (instruction.property_projection.has_value())
                    out << " projection="
                        << property_projection_text(*instruction.property_projection);
                if (instruction.opcode == MirOpcode::Perform) {
                    if (instruction.static_handler.has_value())
                        out << " static-handler=#" << *instruction.static_handler;
                }
                for (const auto &clause : instruction.catch_clauses) {
                    out << " " << program.types.display(clause.pattern.effect_type) << "."
                        << clause.pattern.operation << " -> block#" << clause.target;
                }
                if (instruction.opcode == MirOpcode::HandleBegin) {
                    out << " handlers=" << instruction.handler_bindings.size();
                    for (const auto &binding : instruction.handler_bindings)
                        out << " effect#" << binding.effect_type << ":"
                            << binding.operations.size();
                    for (const auto &binding : instruction.handler_bindings)
                        for (const auto &operation : binding.operations)
                            out << " " << operation.name << " entry#" << operation.entry;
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
                out << "      edge#" << edge.id << " kind=" << edge_text(edge.kind) << " target=#"
                    << edge.target << " span=" << span_text(edge.span);
                out << "\n";
            }
        }
        if (!function.pointer_facts.empty())
            out << "  pointers:\n";
        for (const auto &fact : function.pointer_facts)
            out << "    value=%" << fact.value << " proven=" << (fact.proven ? "true" : "false")
                << "\n";
        for (const auto &point : function.continuation_points) {
            out << "  continuation ins#" << point.instruction << " resume=#" << point.resume_block
                << " effects=[";
            for (std::size_t index = 0; index < point.effects.size(); ++index) {
                if (index != 0)
                    out << ", ";
                out << program.types.display(point.effects[index]);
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
                out << program.types.display(point.frame_types[index]);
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
