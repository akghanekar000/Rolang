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

std::vector<std::string> execute(rolang::ir::Module& module) {
    require_verified(module);
    rolang::ir::Interpreter interpreter({1'000'000, 128, false});
    interpreter.run(module);
    return interpreter.output();
}

void require_runtime_error(rolang::ir::Module& module, const std::string& expected) {
    try {
        (void)execute(module);
    } catch (const std::exception& error) {
        require(std::string(error.what()).find(expected) != std::string::npos,
                "expected runtime error '" + expected + "', got '" + error.what() + "'");
        return;
    }
    throw std::runtime_error("expected optimized IR runtime error: " + expected);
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

void test_constant_propagation_and_reassignment() {
    auto module = lower_source(
        "value = 10\n"
        "first = value + 5\n"
        "value = 20\n"
        "second = value\n");
    require(count_instructions<rolang::ir::LoadVariable>(module) == 2 &&
                count_instructions<rolang::ir::BinaryOperation>(module) == 1,
            "unoptimized test IR should contain variable loads");
    const auto report = optimize(module);
    require(report.changed(), "constant propagation should report changes");
    require(report.passes.size() == 2 &&
                report.passes[1].name == "constant-propagation" &&
                report.passes[1].changed,
            "optimization report should identify constant propagation");
    require(count_instructions<rolang::ir::LoadVariable>(module) == 0,
            "loads after constant stores should be propagated within a block");
    require(count_instructions<rolang::ir::BinaryOperation>(module) == 0,
            "folding should revisit operations made constant by propagation");

    std::vector<std::int64_t> integer_constants;
    for (const auto& function : module.functions)
        for (const auto& block : function.blocks)
            for (const auto& instruction : block.instructions)
                if (const auto* constant = std::get_if<rolang::ir::Constant>(&instruction.data))
                    if (const auto* integer = std::get_if<std::int64_t>(&constant->value))
                        integer_constants.push_back(*integer);
    require(integer_constants == std::vector<std::int64_t>{10, 10, 5, 15, 20, 20},
            "reassignment should update the propagated constant instead of reusing stale data");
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
        "logic = False and True\n");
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
}

void test_calls_are_not_folded() {
    auto module = lower_source(
        "def answer():\n"
        "    return 40 + 2\n"
        "value = answer()\n"
        "print(value)\n");
    const std::size_t calls = count_instructions<rolang::ir::Call>(module);
    require(calls == 2, "test IR should have user and print calls");
    optimize(module);
    require(count_instructions<rolang::ir::Call>(module) == calls,
            "optimizer must not fold or remove function calls");
    require(execute(module) == std::vector<std::string>{"42"},
            "folding inside a function should not change its call result");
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
             {"print(1 / 0)\n", "division by zero"},
             {"print(1 % 0)\n", "modulo by zero"},
             {"print(1e308 * 1e308)\n", "arithmetic result is not finite"}}) {
        auto module = lower_source(item.first);
        const auto report = optimize(module);
        (void)report;
        require(count_instructions<rolang::ir::BinaryOperation>(module) == 1,
                "failing constant operation must remain executable");
        require_verified(module);
        require_runtime_error(module, item.second);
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
        test_constant_propagation_and_reassignment();
        test_branches_loops_and_phi_are_conservative();
        test_calls_are_not_folded();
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
