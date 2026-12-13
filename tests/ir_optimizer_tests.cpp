#include "ir/ir.hpp"
#include "ir/ir_interpreter.hpp"
#include "ir/ir_optimizer.hpp"
#include "ir/ir_verifier.hpp"
#include "semantic/semantic_analyzer.hpp"

#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

rolang::ir::Module lower_source(const std::string& source) {
    const auto tree = rolang::parse(rolang::tokenize(source));
    const auto analysis = rolang::semantics::SemanticAnalyzer{}.analyze(tree);
    require(!analysis.has_errors(), "optimizer test source failed semantic analysis");
    return rolang::ir::lower(tree, analysis, "optimizer_test.rol");
}

void require_verified(const rolang::ir::Module& module) {
    const auto diagnostics = rolang::ir::verify(module);
    require(diagnostics.empty(),
            diagnostics.empty() ? "" : rolang::ir::format_diagnostic(diagnostics.front()));
}

rolang::ir::OptimizationReport optimize(rolang::ir::Module& module) {
    auto passes = rolang::ir::make_optimization_pipeline();
    return passes.run_verified(module);
}

template <typename T>
std::size_t count_instructions(const rolang::ir::Module& module) {
    std::size_t count = 0;
    for (const auto& function : module.functions)
        for (const auto& block : function.blocks)
            for (const auto& instruction : block.instructions)
                count += std::holds_alternative<T>(instruction.data) ? 1U : 0U;
    return count;
}

template <typename T>
std::size_t count_terminators(const rolang::ir::Module& module) {
    std::size_t count = 0;
    for (const auto& function : module.functions)
        for (const auto& block : function.blocks)
            if (block.terminator)
                count += std::holds_alternative<T>(block.terminator->data) ? 1U : 0U;
    return count;
}

std::size_t count_blocks(const rolang::ir::Module& module) {
    std::size_t count = 0;
    for (const auto& function : module.functions) count += function.blocks.size();
    return count;
}

std::vector<std::string> execute(rolang::ir::Module& module) {
    require_verified(module);
    rolang::ir::Interpreter interpreter({1'000'000, 128, false});
    interpreter.run(module);
    return interpreter.output();
}

void require_same_output(rolang::ir::Module& unoptimized,
                         rolang::ir::Module& optimized) {
    require(execute(unoptimized) == execute(optimized),
            "optimized IR output should match unoptimized IR execution");
}

std::string runtime_error_message(rolang::ir::Module& module) {
    try {
        (void)execute(module);
    } catch (const std::exception& error) {
        return error.what();
    }
    throw std::runtime_error("expected IR runtime error");
}

void require_runtime_error(rolang::ir::Module& unoptimized,
                           rolang::ir::Module& optimized,
                           const std::string& expected) {
    const std::string before = runtime_error_message(unoptimized);
    const std::string after = runtime_error_message(optimized);
    require(before.find(expected) != std::string::npos,
            "expected unoptimized runtime error '" + expected + "', got '" + before + "'");
    require(after.find(expected) != std::string::npos,
            "expected optimized runtime error '" + expected + "', got '" + after + "'");
}

void test_integer_float_boolean_and_nested_folding() {
    auto module = lower_source(
        "integer = 10 + 20\n"
        "floating = 1.5 * 2.0\n"
        "division = 1 / 4\n"
        "boolean = (1 < 2) == True\n"
        "nested = (2 + 3) * (4 - 1)\n"
        "print(integer, floating, division, boolean, nested)\n");
    require(count_instructions<rolang::ir::BinaryOperation>(module) == 8,
            "unoptimized test IR should contain constant operations");
    const auto report = optimize(module);
    require(report.changed(), "constant-folding pipeline should report changes");
    require(!report.passes.empty() && report.passes.front().name == "constant-folding" &&
                report.passes.front().changed,
            "optimization report should identify the constant-folding pass");
    require(count_instructions<rolang::ir::BinaryOperation>(module) == 0,
            "nested constant operations should all be folded");
    require(count_instructions<rolang::ir::Constant>(module) >= 9,
            "folded operations should be represented as typed constants");
    require_verified(module);
    require(execute(module) ==
                std::vector<std::string>{"30 3 0.25 True 15"},
            "folded results should preserve integer, float, and Boolean values");
}

void test_unary_string_and_nested_folding() {
    auto module = lower_source(
        "print(+2, -3, not False, \"ro\" + \"lang\", -(+2) + 10, "
        "not (not True), (\"a\" + \"b\") + (\"c\" + \"d\"))\n");
    require(count_instructions<rolang::ir::UnaryOperation>(module) >= 5,
            "unoptimized test IR should contain unary operations");
    require(count_instructions<rolang::ir::BinaryOperation>(module) >= 4,
            "unoptimized test IR should contain string and nested operations");
    optimize(module);
    require(count_instructions<rolang::ir::UnaryOperation>(module) == 0 &&
                count_instructions<rolang::ir::BinaryOperation>(module) == 0,
            "constant unary, string, and nested operations should all be folded");
    require(execute(module) ==
                std::vector<std::string>{"2 -3 True rolang 8 True abcd"},
            "unary, string, and nested folds should preserve their values");
}

void test_constant_propagation_and_reassignment() {
    auto module = lower_source(
        "value = 10\n"
        "first = value + 5\n"
        "value = 20\n"
        "second = value + 5\n"
        "value = 30\n"
        "third = value + 5\n"
        "print(first, second, third, value)\n");
    auto unoptimized = module;
    require(count_instructions<rolang::ir::LoadVariable>(module) >= 7 &&
                count_instructions<rolang::ir::BinaryOperation>(module) == 3,
            "unoptimized test IR should contain variable loads");
    const auto report = optimize(module);
    require(report.changed(), "constant propagation should report changes");
    require(report.passes.size() == 3 &&
                report.passes[1].name == "constant-propagation" &&
                report.passes[1].changed,
            "optimization report should identify constant propagation");
        require(count_instructions<rolang::ir::LoadVariable>(module) == 1,
            "only the print callee load should remain after propagation");
    require(count_instructions<rolang::ir::BinaryOperation>(module) == 0,
            "folding should revisit operations made constant by propagation");
        require_same_output(unoptimized, module);
        require(execute(module) == std::vector<std::string>{"15 25 35 30"},
            "each reassignment should replace the previous propagated value");
    require_verified(module);
}

void test_branches_loops_and_phi_are_conservative() {
    auto module = lower_source(
        "value = 1\n"
        "if True:\n"
        "    value = 2\n"
        "result = value\n"
        "count = 0\n"
        "while count < 2:\n"
        "    count = count + 1\n"
        "logic = False and True\n"
        "print(value, count, logic)\n");
    auto unoptimized = module;
    const std::size_t phi_before = count_instructions<rolang::ir::Phi>(module);
    require(phi_before == 1, "test program should lower short-circuit logic to a phi");
    optimize(module);
    require_verified(module);
    require(count_instructions<rolang::ir::Phi>(module) == phi_before,
            "optimizer must preserve phi nodes without proving their incoming values");

    bool merge_load_remains = false;
    bool loop_load_remains = false;
    for (const auto& function : module.functions) {
        for (const auto& block : function.blocks) {
            const bool has_branch = block.terminator &&
                std::holds_alternative<rolang::ir::BranchTruthy>(block.terminator->data);
            for (const auto& instruction : block.instructions) {
                if (const auto* load = std::get_if<rolang::ir::LoadVariable>(&instruction.data)) {
                    if (load->name == "value" && block.id > 0) merge_load_remains = true;
                    if (load->name == "count" && has_branch) loop_load_remains = true;
                }
            }
        }
    }
    require(merge_load_remains,
            "constant propagation must not cross a control-flow merge");
    require(loop_load_remains,
            "constant propagation must not assume loop-carried values are invariant");
    require_same_output(unoptimized, module);
    require(execute(module) == std::vector<std::string>{"2 2 False"},
            "optimized branches, loops, and phi execution should preserve results");
}

void test_constant_true_and_false_branches() {
    for (const auto& item : std::vector<std::pair<std::string, std::string>>{
             {"if True:\n    print(\"true\")\nelse:\n    print(\"false\")\n",
              "true"},
             {"if False:\n    print(\"true\")\nelse:\n    print(\"false\")\n",
              "false"}}) {
        auto unoptimized = lower_source(item.first);
        auto module = unoptimized;
        const auto report = optimize(module);
        require(report.passes.size() == 3 &&
                    report.passes[2].name == "control-flow-simplification" &&
                    report.passes[2].changed && report.passes[2].rewrites > 0,
                "optimization report should describe control-flow simplification");
        require(count_terminators<rolang::ir::BranchTruthy>(module) == 0,
                "constant Boolean conditions should become unconditional branches");
        require_same_output(unoptimized, module);
        require(execute(module) == std::vector<std::string>{item.second},
                "constant branch should preserve the selected path");
        require_verified(module);
    }
}

void test_unreachable_blocks_and_phi_inputs_are_removed() {
    auto module = lower_source(
        "result = False and True\n"
        "print(result)\n");
    const std::size_t blocks_before = count_blocks(module);
    require(count_instructions<rolang::ir::Phi>(module) == 1,
            "short-circuit expression should contain a phi");
    auto unoptimized = module;
    optimize(module);

    require(count_blocks(module) < blocks_before,
            "blocks made unreachable by a constant branch should be removed");
    require(count_terminators<rolang::ir::BranchTruthy>(module) == 0,
            "the constant short-circuit branch should be unconditional");
    bool found_single_input_phi = false;
    for (const auto& function : module.functions) {
        for (const auto& block : function.blocks) {
            for (const auto& instruction : block.instructions) {
                if (const auto* phi = std::get_if<rolang::ir::Phi>(&instruction.data)) {
                    found_single_input_phi = phi->incoming.size() == 1;
                    require(phi->incoming.front().first < function.blocks.size(),
                            "phi predecessor IDs should be remapped with retained blocks");
                }
            }
        }
    }
    require(found_single_input_phi,
            "phi inputs from removed CFG edges should be discarded");
    require_verified(module);
    require_same_output(unoptimized, module);
    require(execute(module) == std::vector<std::string>{"False"},
            "phi execution should use the surviving predecessor value");
}

void test_multiple_simplifications_preserve_return_and_side_effects() {
    auto module = lower_source(
        "def record(value):\n"
        "    print(value)\n"
        "    return value\n"
        "def choose():\n"
        "    if True:\n"
        "        if False:\n"
        "            record(\"wrong\")\n"
        "        else:\n"
        "            return record(\"kept\")\n"
        "    return record(\"fallback\")\n"
        "if True:\n"
        "    result = choose()\n"
        "else:\n"
        "    result = record(\"unreachable\")\n"
        "print(result)\n");
    auto unoptimized = module;
    const std::size_t calls_before = count_instructions<rolang::ir::Call>(module);
    const auto report = optimize(module);
    require(report.passes[2].rewrites >= 3,
            "nested and consecutive constant branches should all be simplified");
    require(count_terminators<rolang::ir::BranchTruthy>(module) == 0,
            "all reachable constant conditional branches should be simplified");
    require(count_instructions<rolang::ir::Call>(module) < calls_before,
            "calls in unreachable blocks may be removed with those blocks");
    require(count_instructions<rolang::ir::Call>(module) >= 3,
            "calls on reachable paths must remain intact");
    require_same_output(unoptimized, module);
    require(execute(module) == std::vector<std::string>{"kept", "kept"},
            "reachable call side effects and function return behavior should be preserved");
    require_verified(module);
}

void test_trapping_branch_conditions_remain_executable() {
    auto unoptimized = lower_source(
        "if 1 / 0:\n"
        "    print(\"unreachable\")\n"
        "print(\"after\")\n");
    auto module = unoptimized;
    optimize(module);
    require(count_instructions<rolang::ir::BinaryOperation>(module) == 1,
            "potentially trapping arithmetic must not be deleted");
    require(count_terminators<rolang::ir::BranchTruthy>(module) == 1,
            "a trapping non-Boolean condition must not be assumed constant");
    require_runtime_error(unoptimized, module, "division by zero");
    require_verified(module);
}

void test_optimized_execution_matches_unoptimized_control_flow() {
    auto unoptimized = lower_source(
        "def emit(value):\n"
        "    print(value)\n"
        "    return value\n"
        "flag = True\n"
        "result = (flag and emit(\"left\")) or emit(\"right\")\n"
        "if False:\n"
        "    emit(\"dead\")\n"
        "else:\n"
        "    print(result)\n");
    auto optimized = unoptimized;
    optimize(optimized);
    require_same_output(unoptimized, optimized);
    require(execute(optimized) == std::vector<std::string>{"left", "True"},
            "optimized IR should preserve output and selected side effects");
}

void test_calls_invalidate_variable_constants() {
    auto module = lower_source(
        "value = 10\n"
        "def observe():\n"
        "    return value\n"
        "observed = observe()\n"
        "print(value, observed)\n");
    auto unoptimized = module;
    const std::size_t calls = count_instructions<rolang::ir::Call>(module);
    require(calls == 2, "test IR should have user and print calls");
    optimize(module);
    require(count_instructions<rolang::ir::Call>(module) == calls,
            "optimizer must not fold or remove function calls");

    bool load_after_call_remains = false;
    for (const auto& function : module.functions) {
        if (!function.module_entry) continue;
        for (const auto& block : function.blocks) {
            bool saw_call = false;
            for (const auto& instruction : block.instructions) {
                if (std::holds_alternative<rolang::ir::Call>(instruction.data))
                    saw_call = true;
                if (saw_call) {
                    if (const auto* load =
                            std::get_if<rolang::ir::LoadVariable>(&instruction.data))
                        load_after_call_remains |= load->name == "value";
                }
            }
        }
    }
    require(load_after_call_remains,
            "a call must invalidate known variable constants for later loads");
    require_same_output(unoptimized, module);
    require(execute(module) == std::vector<std::string>{"10 10"},
            "calls must preserve subsequent global reads");
}

void test_propagation_does_not_cross_function_boundaries() {
    auto module = lower_source(
        "value = 10\n"
        "def read_value():\n"
        "    return value\n"
        "result = read_value()\n");
    optimize(module);
    bool function_load_remains = false;
    for (const auto& function : module.functions) {
        if (function.name != "read_value") continue;
        for (const auto& block : function.blocks)
            for (const auto& instruction : block.instructions)
                if (const auto* load = std::get_if<rolang::ir::LoadVariable>(&instruction.data))
                    function_load_remains |= load->name == "value";
    }
    require(function_load_remains,
            "constant propagation must not cross function boundaries");
    require(execute(module).empty(), "test function should not print output");
}

void test_runtime_errors_are_not_folded_away() {
    for (const auto& item : std::vector<std::pair<std::string, std::string>>{
             {"print(9223372036854775807 + 1)\n", "integer overflow"},
             {"print(-(-9223372036854775808))\n", "integer overflow"},
             {"print(1 / 0)\n", "division by zero"},
             {"print(1 % 0)\n", "modulo by zero"},
             {"print(1e308 * 1e308)\n", "arithmetic result is not finite"}}) {
        auto unoptimized = lower_source(item.first);
        auto module = unoptimized;
        optimize(module);
        require(count_instructions<rolang::ir::BinaryOperation>(module) +
                count_instructions<rolang::ir::UnaryOperation>(module) == 1,
                "failing constant operation must remain executable");
        require_verified(module);
        require_runtime_error(unoptimized, module, item.second);
    }
}

class InvalidatingPass final : public rolang::ir::OptimizationPass {
public:
    rolang::ir::PassResult run(rolang::ir::Module& module) override {
        auto& terminator = module.functions.front().blocks.front().terminator;
        terminator = rolang::ir::Terminator{
            rolang::ir::Branch{999}, rolang::ir::SourceLocation{}};
        return {"test-invalid-pass", true, 1};
    }
};

void test_verified_pass_manager_rejects_invalid_optimized_ir() {
    auto module = lower_source("pass\n");
    rolang::ir::PassManager manager;
    manager.add(std::make_unique<InvalidatingPass>());
    try {
        (void)manager.run_verified(module);
    } catch (const std::exception& error) {
        require(std::string(error.what()).find("optimized IR verification failed") !=
                    std::string::npos,
                "pass manager should report invalid optimized IR clearly");
        require(std::string(error.what()).find("branch target bb999") !=
                    std::string::npos,
                "invalid optimized IR diagnostic should include the verifier reason");
        return;
    }
    throw std::runtime_error("verified pass manager accepted invalid optimized IR");
}

} // namespace

int main() {
    try {
        test_integer_float_boolean_and_nested_folding();
        test_unary_string_and_nested_folding();
        test_constant_propagation_and_reassignment();
        test_branches_loops_and_phi_are_conservative();
        test_constant_true_and_false_branches();
        test_unreachable_blocks_and_phi_inputs_are_removed();
        test_multiple_simplifications_preserve_return_and_side_effects();
        test_trapping_branch_conditions_remain_executable();
        test_optimized_execution_matches_unoptimized_control_flow();
        test_calls_invalidate_variable_constants();
        test_propagation_does_not_cross_function_boundaries();
        test_runtime_errors_are_not_folded_away();
        test_verified_pass_manager_rejects_invalid_optimized_ir();
    } catch (const std::exception& error) {
        std::cerr << "IR optimizer test failure: " << error.what() << '\n';
        return 1;
    }
    std::cout << "IR optimizer tests passed\n";
    return 0;
}
