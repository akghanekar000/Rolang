#include "ir/ir.hpp"

#include <charconv>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <type_traits>

namespace rolang::ir {
namespace {

ValueType value_type(semantics::TypeKind type) {
    switch (type) {
        case semantics::TypeKind::Dynamic: return ValueType::Dynamic;
        case semantics::TypeKind::None: return ValueType::Null;
        case semantics::TypeKind::Bool: return ValueType::Boolean;
        case semantics::TypeKind::Int64: return ValueType::Int64;
        case semantics::TypeKind::Float64: return ValueType::Float64;
        case semantics::TypeKind::String: return ValueType::String;
        case semantics::TypeKind::List: return ValueType::List;
        case semantics::TypeKind::Function: return ValueType::Function;
        case semantics::TypeKind::Error: break;
    }
    throw std::runtime_error("cannot lower an expression with semantic type Error");
}

const char* value_type_name(ValueType type) {
    switch (type) {
        case ValueType::Dynamic: return "dynamic";
        case ValueType::Int64: return "i64";
        case ValueType::Float64: return "f64";
        case ValueType::Boolean: return "bool";
        case ValueType::String: return "string";
        case ValueType::List: return "list";
        case ValueType::Null: return "null";
        case ValueType::Function: return "function";
    }
    throw std::logic_error("unknown IR value type");
}

SourceLocation location(const Node& node) {
    return {node.line, node.column};
}

void require_children(const Node& node, std::size_t minimum, std::size_t maximum,
                      const char* construct) {
    if (node.children.size() < minimum || node.children.size() > maximum)
        throw std::runtime_error(std::string("invalid ") + construct +
                                 " node: unexpected number of children");
}

class Lowerer;

class FunctionBuilder {
public:
    FunctionBuilder(Lowerer& lowerer, FunctionId function);

    void lower_statement(const Node& node);
    void lower_statements(const std::vector<Node>& statements);
    void finish(SourceLocation location);

private:
    Lowerer& lowerer_;
    FunctionId function_;
    std::optional<BlockId> current_ = 0;
    TemporaryId next_temporary_ = 0;

    BasicBlock& current_block();
    BlockId add_block();
    Value new_value(ValueType type);
    Value emit_constant(ConstantValue value, ValueType type, SourceLocation source);
    void emit(InstructionData data, SourceLocation source);
    void terminate(TerminatorData data, SourceLocation source);
    void branch(BlockId target, SourceLocation source);
    void lower_if(const Node& node);
    void lower_while(const Node& node);
    Value lower_expression(const Node& node);
    Value lower_logical(const Node& node);
    Value expression_type(const Node& node) const;
};

class Lowerer {
public:
    explicit Lowerer(std::string source_name) {
        module_.source_name = std::move(source_name);
    }

    Module run(const Node& root, const semantics::AnalysisResult& analysis) {
        if (root.kind != NodeKind::Program)
            throw std::runtime_error("IR lowering requires a program root");
        if (analysis.has_errors())
            throw std::runtime_error("cannot lower a program with semantic errors");

        analysis_ = &analysis;
        module_.entry = add_function("<module>", {}, root, true);
        return std::move(module_);
    }

    const semantics::AnalysisResult& analysis() const {
        return *analysis_;
    }

    Module& module() {
        return module_;
    }

    FunctionId add_function(const std::string& name, const std::vector<std::string>& parameters,
                            const Node& body, bool module_entry) {
        if (module_.functions.size() >= std::numeric_limits<FunctionId>::max())
            throw std::runtime_error("IR function limit exceeded");
        const auto id = static_cast<FunctionId>(module_.functions.size());
        Function function;
        function.id = id;
        function.name = name;
        function.parameters = parameters;
        function.module_entry = module_entry;
        module_.functions.push_back(std::move(function));
        FunctionBuilder builder(*this, id);
        builder.lower_statement(body);
        builder.finish(location(body));
        return id;
    }

private:
    Module module_;
    const semantics::AnalysisResult* analysis_ = nullptr;
};

FunctionBuilder::FunctionBuilder(Lowerer& lowerer, FunctionId function)
    : lowerer_(lowerer), function_(function) {
    BasicBlock entry;
    entry.id = 0;
    lowerer_.module().functions.at(function_).blocks.push_back(std::move(entry));
}

BasicBlock& FunctionBuilder::current_block() {
    if (!current_) throw std::logic_error("IR instruction emitted without an active block");
    return lowerer_.module().functions.at(function_).blocks.at(*current_);
}

BlockId FunctionBuilder::add_block() {
    auto& blocks = lowerer_.module().functions.at(function_).blocks;
    if (blocks.size() >= std::numeric_limits<BlockId>::max())
        throw std::runtime_error("IR basic block limit exceeded");
    const auto id = static_cast<BlockId>(blocks.size());
    BasicBlock block;
    block.id = id;
    blocks.push_back(std::move(block));
    return id;
}

Value FunctionBuilder::new_value(ValueType type) {
    if (next_temporary_ == std::numeric_limits<TemporaryId>::max())
        throw std::runtime_error("IR temporary value limit exceeded");
    return {next_temporary_++, type};
}

Value FunctionBuilder::emit_constant(ConstantValue value, ValueType type, SourceLocation source) {
    Value result = new_value(type);
    emit(Constant{result, std::move(value)}, source);
    return result;
}

void FunctionBuilder::emit(InstructionData data, SourceLocation source) {
    current_block().instructions.push_back({std::move(data), source});
}

void FunctionBuilder::terminate(TerminatorData data, SourceLocation source) {
    BasicBlock& block = current_block();
    if (block.terminator) throw std::logic_error("IR basic block already has a terminator");
    block.terminator = Terminator{std::move(data), source};
    current_.reset();
}

void FunctionBuilder::branch(BlockId target, SourceLocation source) {
    terminate(Branch{target}, source);
}

Value FunctionBuilder::expression_type(const Node& node) const {
    const auto found = lowerer_.analysis().inferred_types.find(&node);
    if (found == lowerer_.analysis().inferred_types.end())
        throw std::runtime_error("semantic analysis result does not match the AST");
    return {0, value_type(found->second.kind)};
}

void FunctionBuilder::lower_statements(const std::vector<Node>& statements) {
    for (const Node& statement : statements) {
        if (!current_) break;
        lower_statement(statement);
    }
}

void FunctionBuilder::lower_statement(const Node& node) {
    if (!current_) return;
    switch (node.kind) {
        case NodeKind::Program:
        case NodeKind::Block:
            lower_statements(node.children);
            return;
        case NodeKind::Function: {
            require_children(node, 1, 1, "function");
            const FunctionId function = lowerer_.add_function(
                node.text, node.params, node.children.front(), false);
            const Value result = new_value(ValueType::Function);
            emit(MakeFunction{result, function}, location(node));
            emit(StoreVariable{node.text, result}, location(node));
            return;
        }
        case NodeKind::If:
            require_children(node, 2, 3, "if");
            lower_if(node);
            return;
        case NodeKind::While:
            require_children(node, 2, 2, "while");
            lower_while(node);
            return;
        case NodeKind::Return: {
            require_children(node, 0, 1, "return");
            Value returned;
            if (node.children.empty())
                returned = emit_constant(std::monostate{}, ValueType::Null, location(node));
            else
                returned = lower_expression(node.children.front());
            terminate(Return{returned}, location(node));
            return;
        }
        case NodeKind::Pass:
            require_children(node, 0, 0, "pass");
            return;
        case NodeKind::Assign: {
            require_children(node, 1, 1, "assignment");
            Value source = lower_expression(node.children.front());
            emit(StoreVariable{node.text, source}, location(node));
            return;
        }
        case NodeKind::IndexAssign: {
            require_children(node, 3, 3, "indexed assignment");
            Value list = lower_expression(node.children[0]);
            Value index = lower_expression(node.children[1]);
            Value source = lower_expression(node.children[2]);
            emit(IndexSet{list, index, source}, location(node));
            return;
        }
        case NodeKind::Expression:
            require_children(node, 1, 1, "expression statement");
            (void)lower_expression(node.children.front());
            return;
        default:
            throw std::runtime_error("unsupported statement node in IR lowering");
    }
}

void FunctionBuilder::lower_if(const Node& node) {
    Value condition = lower_expression(node.children[0]);
    const BlockId then_block = add_block();
    const BlockId else_block = node.children.size() == 3 ? add_block() : 0;
    const BlockId merge_block = add_block();
    const BlockId false_target = node.children.size() == 3 ? else_block : merge_block;
    terminate(BranchTruthy{condition, then_block, false_target}, location(node));

    current_ = then_block;
    lower_statement(node.children[1]);
    const bool then_falls_through = current_.has_value();
    if (then_falls_through) branch(merge_block, location(node));

    bool else_falls_through = true;
    if (node.children.size() == 3) {
        current_ = else_block;
        lower_statement(node.children[2]);
        else_falls_through = current_.has_value();
        if (else_falls_through) branch(merge_block, location(node));
    }

    if (then_falls_through || else_falls_through) {
        current_ = merge_block;
    } else {
        auto& merge = lowerer_.module().functions.at(function_).blocks.at(merge_block);
        merge.terminator = Terminator{Unreachable{}, location(node)};
        current_.reset();
    }
}

void FunctionBuilder::lower_while(const Node& node) {
    const BlockId condition_block = add_block();
    const BlockId body_block = add_block();
    const BlockId exit_block = add_block();
    branch(condition_block, location(node));

    current_ = condition_block;
    Value condition = lower_expression(node.children[0]);
    terminate(BranchTruthy{condition, body_block, exit_block}, location(node));

    current_ = body_block;
    lower_statement(node.children[1]);
    if (current_) branch(condition_block, location(node));

    current_ = exit_block;
}

Value FunctionBuilder::lower_logical(const Node& node) {
    require_children(node, 2, 2, "logical operation");
    Value left = lower_expression(node.children[0]);
    const BlockId right_block = add_block();
    const BlockId short_block = add_block();
    const BlockId merge_block = add_block();
    const bool is_and = node.text == "and";
    terminate(BranchTruthy{left, is_and ? right_block : short_block,
                           is_and ? short_block : right_block}, location(node));

    current_ = short_block;
    Value short_value = emit_constant(!is_and, ValueType::Boolean, location(node));
    const BlockId short_predecessor = *current_;
    branch(merge_block, location(node));

    current_ = right_block;
    Value right = lower_expression(node.children[1]);
    Value right_boolean = new_value(ValueType::Boolean);
    emit(Truthiness{right_boolean, right}, location(node));
    const BlockId right_predecessor = *current_;
    branch(merge_block, location(node));

    current_ = merge_block;
    Value result = new_value(ValueType::Boolean);
    std::vector<std::pair<BlockId, Value>> incoming;
    incoming.emplace_back(short_predecessor, short_value);
    incoming.emplace_back(right_predecessor, right_boolean);
    emit(Phi{result, std::move(incoming)}, location(node));
    return result;
}

Value FunctionBuilder::lower_expression(const Node& node) {
    switch (node.kind) {
        case NodeKind::Literal: {
            require_children(node, 0, 0, "literal");
            Value typed = expression_type(node);
            if (node.string_literal)
                return emit_constant(node.text, typed.type, location(node));
            if (node.text == "True")
                return emit_constant(true, ValueType::Boolean, location(node));
            if (node.text == "False")
                return emit_constant(false, ValueType::Boolean, location(node));
            if (node.text == "None")
                return emit_constant(std::monostate{}, ValueType::Null, location(node));
            if (node.integer_literal)
                return emit_constant(node.integer, ValueType::Int64, location(node));
            return emit_constant(node.number, ValueType::Float64, location(node));
        }
        case NodeKind::Name: {
            require_children(node, 0, 0, "name");
            Value result = new_value(expression_type(node).type);
            emit(LoadVariable{result, node.text}, location(node));
            return result;
        }
        case NodeKind::Unary: {
            require_children(node, 1, 1, "unary operation");
            Value operand = lower_expression(node.children.front());
            Value result = new_value(expression_type(node).type);
            emit(UnaryOperation{result, node.text, operand}, location(node));
            return result;
        }
        case NodeKind::Binary: {
            require_children(node, 2, 2, "binary operation");
            if (node.text == "and" || node.text == "or") return lower_logical(node);
            Value left = lower_expression(node.children[0]);
            Value right = lower_expression(node.children[1]);
            Value result = new_value(expression_type(node).type);
            emit(BinaryOperation{result, node.text, left, right}, location(node));
            return result;
        }
        case NodeKind::Call: {
            require_children(node, 1, std::numeric_limits<std::size_t>::max(), "call");
            Value callee = lower_expression(node.children.front());
            std::vector<Value> arguments;
            arguments.reserve(node.children.size() - 1);
            for (std::size_t i = 1; i < node.children.size(); ++i)
                arguments.push_back(lower_expression(node.children[i]));
            Value result = new_value(expression_type(node).type);
            emit(Call{result, callee, std::move(arguments)}, location(node));
            return result;
        }
        case NodeKind::List: {
            std::vector<Value> elements;
            elements.reserve(node.children.size());
            for (const Node& element : node.children)
                elements.push_back(lower_expression(element));
            Value result = new_value(ValueType::List);
            emit(MakeList{result, std::move(elements)}, location(node));
            return result;
        }
        case NodeKind::Index: {
            require_children(node, 2, 2, "index expression");
            Value list = lower_expression(node.children[0]);
            Value index = lower_expression(node.children[1]);
            Value result = new_value(ValueType::Dynamic);
            emit(IndexGet{result, list, index}, location(node));
            return result;
        }
        default:
            throw std::runtime_error("unsupported expression node in IR lowering");
    }
}

void FunctionBuilder::finish(SourceLocation source) {
    if (!current_) return;
    Value result = emit_constant(std::monostate{}, ValueType::Null, source);
    terminate(Return{result}, source);
}

void print_value(std::ostream& out, Value value) {
    out << '%' << value.id << ':' << value_type_name(value.type);
}

std::string format_constant(const Constant& constant) {
    return std::visit([](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, std::monostate>) {
            return std::string("null");
        } else if constexpr (std::is_same_v<T, bool>) {
            return std::string(value ? "true" : "false");
        } else if constexpr (std::is_same_v<T, std::string>) {
            std::ostringstream out;
            out << std::quoted(value);
            return out.str();
        } else if constexpr (std::is_same_v<T, double>) {
            char buffer[128];
            const auto converted = std::to_chars(buffer, buffer + sizeof(buffer), value);
            if (converted.ec != std::errc{})
                throw std::runtime_error("failed to format IR floating-point constant");
            return std::string(buffer, converted.ptr);
        } else {
            return std::to_string(value);
        }
    }, constant.value);
}

} // namespace

Module lower(const Node& root, const semantics::AnalysisResult& analysis,
             std::string source_name) {
    return Lowerer(std::move(source_name)).run(root, analysis);
}

std::string format(const Module& module) {
    std::ostringstream out;
    out << "module " << module.source_name << " entry @"
        << module.functions.at(module.entry).name << '#' << module.entry << '\n';
    for (const Function& function : module.functions) {
        out << "function @" << function.name << '#' << function.id << '(';
        for (std::size_t i = 0; i < function.parameters.size(); ++i) {
            if (i != 0) out << ", ";
            out << '%' << function.parameters[i] << ":dynamic";
        }
        out << ") {\n";
        for (const BasicBlock& block : function.blocks) {
            out << "  bb" << block.id << ":\n";
            for (const Instruction& instruction : block.instructions) {
                out << "    ";
                std::visit([&](const auto& data) {
                    using T = std::decay_t<decltype(data)>;
                    if constexpr (std::is_same_v<T, Constant>) {
                        print_value(out, data.result);
                        out << " = const " << value_type_name(data.result.type) << ' '
                            << format_constant(data);
                    } else if constexpr (std::is_same_v<T, LoadVariable>) {
                        print_value(out, data.result);
                        out << " = load @" << data.name;
                    } else if constexpr (std::is_same_v<T, StoreVariable>) {
                        out << "store @" << data.name << ", ";
                        print_value(out, data.source);
                    } else if constexpr (std::is_same_v<T, UnaryOperation>) {
                        print_value(out, data.result);
                        out << " = unary '" << data.op << "' ";
                        print_value(out, data.operand);
                    } else if constexpr (std::is_same_v<T, BinaryOperation>) {
                        print_value(out, data.result);
                        out << " = binary '" << data.op << "' ";
                        print_value(out, data.left);
                        out << ", ";
                        print_value(out, data.right);
                    } else if constexpr (std::is_same_v<T, Call>) {
                        print_value(out, data.result);
                        out << " = call ";
                        print_value(out, data.callee);
                        out << '(';
                        for (std::size_t i = 0; i < data.arguments.size(); ++i) {
                            if (i != 0) out << ", ";
                            print_value(out, data.arguments[i]);
                        }
                        out << ')';
                    } else if constexpr (std::is_same_v<T, MakeList>) {
                        print_value(out, data.result);
                        out << " = make_list [";
                        for (std::size_t i = 0; i < data.elements.size(); ++i) {
                            if (i != 0) out << ", ";
                            print_value(out, data.elements[i]);
                        }
                        out << ']';
                    } else if constexpr (std::is_same_v<T, IndexGet>) {
                        print_value(out, data.result);
                        out << " = index ";
                        print_value(out, data.list);
                        out << '[';
                        print_value(out, data.index);
                        out << ']';
                    } else if constexpr (std::is_same_v<T, IndexSet>) {
                        out << "index_store ";
                        print_value(out, data.list);
                        out << '[';
                        print_value(out, data.index);
                        out << "] = ";
                        print_value(out, data.source);
                    } else if constexpr (std::is_same_v<T, MakeFunction>) {
                        print_value(out, data.result);
                        const Function& target = module.functions.at(data.function);
                        out << " = make_function @" << target.name << '#' << data.function;
                    } else if constexpr (std::is_same_v<T, Truthiness>) {
                        print_value(out, data.result);
                        out << " = truthy ";
                        print_value(out, data.operand);
                    } else if constexpr (std::is_same_v<T, Phi>) {
                        print_value(out, data.result);
                        out << " = phi ";
                        for (std::size_t i = 0; i < data.incoming.size(); ++i) {
                            if (i != 0) out << ", ";
                            out << "[bb" << data.incoming[i].first << ": ";
                            print_value(out, data.incoming[i].second);
                            out << ']';
                        }
                    }
                }, instruction.data);
                out << "  ; " << instruction.source.line << ':' << instruction.source.column << '\n';
            }
            if (!block.terminator)
                throw std::runtime_error("cannot format an unterminated IR basic block");
            out << "    ";
            std::visit([&](const auto& terminator) {
                using T = std::decay_t<decltype(terminator)>;
                if constexpr (std::is_same_v<T, Return>) {
                    out << "ret";
                    if (terminator.value) {
                        out << ' ';
                        print_value(out, *terminator.value);
                    }
                } else if constexpr (std::is_same_v<T, Branch>) {
                    out << "br bb" << terminator.target;
                } else if constexpr (std::is_same_v<T, BranchTruthy>) {
                    out << "br.truthy ";
                    print_value(out, terminator.condition);
                    out << ", bb" << terminator.if_true << ", bb" << terminator.if_false;
                } else if constexpr (std::is_same_v<T, Unreachable>) {
                    out << "unreachable";
                }
            }, block.terminator->data);
            out << "  ; " << block.terminator->source.line << ':'
                << block.terminator->source.column << '\n';
        }
        out << "}\n";
    }
    return out.str();
}

} // namespace rolang::ir
