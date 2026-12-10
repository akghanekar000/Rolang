#include "ir/ir.hpp"
#include "semantic/semantic_analyzer.hpp"

#include <iostream>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

rolang::ir::Module lower_source(const std::string& source) {
    const rolang::Node tree = rolang::parse(rolang::tokenize(source));
    const auto analysis = rolang::semantics::SemanticAnalyzer{}.analyze(tree);
    require(!analysis.has_errors(), "test program unexpectedly failed semantic analysis");
    return rolang::ir::lower(tree, analysis, "ir_test.rol");
}

const rolang::ir::Function& function_named(const rolang::ir::Module& module,
                                           const char* name) {
    for (const auto& function : module.functions)
        if (function.name == name) return function;
    throw std::runtime_error(std::string("missing IR function '") + name + "'");
}

template <typename T>
std::size_t count_instructions(const rolang::ir::Function& function) {
    std::size_t count = 0;
    for (const auto& block : function.blocks)
        for (const auto& instruction : block.instructions)
            if (std::holds_alternative<T>(instruction.data)) ++count;
    return count;
}

void test_typed_constants_arithmetic_variables_and_comparisons() {
    const auto module = lower_source(
        "integer = 9223372036854775807\n"
        "floating = 1.25\n"
        "truth = True\n"
        "text = \"rolang\"\n"
        "nothing = None\n"
        "result = integer + floating\n"
        "print(result < 1.0)\n");
    const auto& entry = module.functions.at(module.entry);
    bool has_integer = false;
    bool has_float = false;
    bool has_boolean = false;
    bool has_string = false;
    bool has_null = false;
    bool has_addition = false;
    bool has_comparison = false;
    bool comparison_returns_boolean = false;
    bool has_store = false;
    bool has_load = false;
    for (const auto& block : entry.blocks) {
        for (const auto& instruction : block.instructions) {
            if (const auto* constant = std::get_if<rolang::ir::Constant>(&instruction.data)) {
                has_integer |= constant->result.type == rolang::ir::ValueType::Int64;
                has_float |= constant->result.type == rolang::ir::ValueType::Float64;
                has_boolean |= constant->result.type == rolang::ir::ValueType::Boolean;
                has_string |= constant->result.type == rolang::ir::ValueType::String;
                has_null |= constant->result.type == rolang::ir::ValueType::Null;
            } else if (const auto* operation =
                           std::get_if<rolang::ir::BinaryOperation>(&instruction.data)) {
                has_addition |= operation->op == "+";
                has_comparison |= operation->op == "<";
                comparison_returns_boolean |=
                    operation->op == "<" &&
                    operation->result.type == rolang::ir::ValueType::Boolean;
            } else if (std::holds_alternative<rolang::ir::StoreVariable>(instruction.data)) {
                has_store = true;
            } else if (std::holds_alternative<rolang::ir::LoadVariable>(instruction.data)) {
                has_load = true;
            }
        }
    }
    require(has_integer && has_float && has_boolean && has_string && has_null,
            "IR constants must retain their language types");
    require(has_addition && has_comparison, "IR must represent arithmetic and comparisons");
    require(comparison_returns_boolean,
            "relational operations must retain their statically known Boolean result type");
    require(has_store && has_load, "IR must represent variable assignment and reads");
}

void test_functions_calls_returns_and_control_flow() {
    const auto module = lower_source(
        "def add(left, right):\n"
        "    if left < right:\n"
        "        return left + right\n"
        "    else:\n"
        "        return left - right\n"
        "value = add(2, 3)\n"
        "while value > 0:\n"
        "    value = value - 1\n");
    const auto& function = function_named(module, "add");
    require(function.parameters == std::vector<std::string>{"left", "right"},
            "IR function parameters must retain their names and order");
    require(count_instructions<rolang::ir::Call>(module.functions.at(module.entry)) == 1,
            "IR must contain the source function call");
    require(count_instructions<rolang::ir::MakeFunction>(module.functions.at(module.entry)) == 1,
            "function declarations must create function values in the parent");
    require(count_instructions<rolang::ir::BinaryOperation>(function) == 3,
            "function body should lower comparison and both arithmetic paths");
    bool has_return = false;
    bool has_conditional_branch = false;
    bool dynamic_comparison_returns_boolean = false;
    for (const auto& block : function.blocks) {
        for (const auto& instruction : block.instructions) {
            if (const auto* operation =
                    std::get_if<rolang::ir::BinaryOperation>(&instruction.data);
                operation && operation->op == "<" &&
                operation->result.type == rolang::ir::ValueType::Boolean)
                dynamic_comparison_returns_boolean = true;
        }
        if (!block.terminator) continue;
        has_return |= std::holds_alternative<rolang::ir::Return>(block.terminator->data);
        has_conditional_branch |=
            std::holds_alternative<rolang::ir::BranchTruthy>(block.terminator->data);
    }
    require(has_return && has_conditional_branch,
            "IR must represent returns and if/else control flow");
    require(dynamic_comparison_returns_boolean,
            "comparisons of dynamic operands still produce Boolean values");

    bool has_loop_branch = false;
    bool has_loop_back_edge = false;
    for (const auto& block : module.functions.at(module.entry).blocks)
        if (block.terminator) {
            has_loop_branch |=
                std::holds_alternative<rolang::ir::BranchTruthy>(block.terminator->data);
            has_loop_back_edge |= std::holds_alternative<rolang::ir::Branch>(block.terminator->data);
        }
    require(has_loop_branch && has_loop_back_edge,
            "IR must represent while-loop conditions and back edges");
}

void test_short_circuit_logic_uses_control_flow_and_phi() {
    const auto module = lower_source("result = False and True or False\n");
    const auto& entry = module.functions.at(module.entry);
    require(count_instructions<rolang::ir::Phi>(entry) == 2,
            "short-circuit Boolean expressions must merge path values");
    require(count_instructions<rolang::ir::Truthiness>(entry) == 2,
            "logical right operands must be converted through IR truthiness");
    require(entry.blocks.size() >= 7,
            "short-circuit Boolean expressions must lower into distinct basic blocks");
}

void test_source_evaluation_order() {
    const auto module = lower_source(
        "def first():\n"
        "    return 1\n"
        "def second():\n"
        "    return 2\n"
        "print(first(), second())\n");
    const auto& entry = module.functions.at(module.entry);
    std::vector<std::string> called_names;
    for (const auto& block : entry.blocks) {
        for (const auto& instruction : block.instructions) {
            const auto* call = std::get_if<rolang::ir::Call>(&instruction.data);
            if (!call) continue;
            bool found_name = false;
            for (const auto& candidate_block : entry.blocks) {
                for (const auto& candidate : candidate_block.instructions) {
                    if (const auto* load = std::get_if<rolang::ir::LoadVariable>(&candidate.data);
                        load && load->result.id == call->callee.id) {
                        called_names.push_back(load->name);
                        found_name = true;
                    }
                }
            }
            require(found_name, "call callee must be represented by a loaded source value");
        }
    }
    require(called_names == std::vector<std::string>{"first", "second", "print"},
            "callee and arguments must be lowered in source evaluation order");
}

void test_semantic_errors_and_unsupported_nodes_are_rejected() {
    const rolang::Node invalid = rolang::parse(rolang::tokenize("print(True + 1)\n"));
    const auto invalid_analysis =
        rolang::semantics::SemanticAnalyzer{}.analyze(invalid);
    require(invalid_analysis.has_errors(), "invalid source should fail semantic analysis");
    try {
        (void)rolang::ir::lower(invalid, invalid_analysis);
        throw std::runtime_error("IR lowering accepted a semantically invalid program");
    } catch (const std::runtime_error& error) {
        require(std::string(error.what()).find("semantic errors") != std::string::npos,
                "IR should report that semantic errors block lowering");
    }

    rolang::Node valid = rolang::parse(rolang::tokenize("pass\n"));
    const auto valid_analysis = rolang::semantics::SemanticAnalyzer{}.analyze(valid);
    valid.children.front().kind = static_cast<rolang::NodeKind>(999);
    try {
        (void)rolang::ir::lower(valid, valid_analysis);
        throw std::runtime_error("IR lowering accepted an unsupported AST node");
    } catch (const std::runtime_error& error) {
        require(std::string(error.what()).find("unsupported statement node") != std::string::npos,
                "unsupported AST nodes should produce a clear lowering error");
    }
}

void test_ir_formatter_displays_generated_blocks_and_instructions() {
    const auto module = lower_source("value = 2 + 3\nprint(value)\n");
    const std::string output = rolang::ir::format(module);
    require(output.find("bb0:") != std::string::npos, "IR output should show basic blocks");
    require(output.find("const i64 2") != std::string::npos,
            "IR output should show typed constants generated from source");
    require(output.find("binary '+'") != std::string::npos,
            "IR output should show generated arithmetic instructions");
    require(output.find("call") != std::string::npos,
            "IR output should show generated call instructions");
}

} // namespace

int main() {
    try {
        test_typed_constants_arithmetic_variables_and_comparisons();
        test_functions_calls_returns_and_control_flow();
        test_short_circuit_logic_uses_control_flow_and_phi();
        test_source_evaluation_order();
        test_semantic_errors_and_unsupported_nodes_are_rejected();
        test_ir_formatter_displays_generated_blocks_and_instructions();
    } catch (const std::exception& error) {
        std::cerr << "IR test failure: " << error.what() << '\n';
        return 1;
    }
    std::cout << "IR tests passed\n";
    return 0;
}
