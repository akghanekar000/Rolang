#include "ir/ir.hpp"
#include "ir/ir_interpreter.hpp"
#include "ir/ir_optimizer.hpp"
#include "ir/ir_verifier.hpp"
#include "semantic/semantic_analyzer.hpp"

#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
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

std::size_t count_variable_loads(const rolang::ir::Function& function,
                                 const std::string& name) {
    std::size_t count = 0;
    for (const auto& block : function.blocks)
        for (const auto& instruction : block.instructions)
            if (const auto* load = std::get_if<rolang::ir::LoadVariable>(&instruction.data);
                load && load->name == name)
                ++count;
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

rolang::ir::Module empty_module() {
    rolang::ir::Module module;
    module.entry = 0;
    rolang::ir::Function entry;
    entry.id = 0;
    entry.name = "<module>";
    entry.module_entry = true;
    entry.blocks.push_back(
        {0, {}, rolang::ir::Terminator{rolang::ir::Return{}, {1, 1}}});
    module.functions.push_back(std::move(entry));
    return module;
}

void add_helper_function(rolang::ir::Module& module) {
    rolang::ir::Function helper;
    helper.id = static_cast<rolang::ir::FunctionId>(module.functions.size());
    helper.name = "helper";
    helper.blocks.push_back(
        {0, {}, rolang::ir::Terminator{rolang::ir::Return{}, {1, 1}}});
    module.functions.push_back(std::move(helper));
}

bool has_result_id(const rolang::ir::Module& module, rolang::ir::TemporaryId id) {
    for (const auto& function : module.functions)
        for (const auto& block : function.blocks)
            for (const auto& instruction : block.instructions) {
                const auto result = std::visit(
                    [](const auto& data) -> std::optional<rolang::ir::Value> {
                        using T = std::decay_t<decltype(data)>;
                        if constexpr (std::is_same_v<T, rolang::ir::StoreVariable> ||
                                      std::is_same_v<T, rolang::ir::IndexSet>)
                            return std::nullopt;
                        else
                            return data.result;
                    },
                    instruction.data);
                if (result && result->id == id) return true;
            }
    return false;
}

rolang::ir::PassResult eliminate_dead_code(rolang::ir::Module& module) {
    require_verified(module);
    rolang::ir::DeadCodeEliminationPass pass;
    auto result = pass.run(module);
    require_verified(module);
    return result;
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
    require(report.passes.size() == 6 &&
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
    const auto report = optimize(module);
    require_verified(module);
    require(count_instructions<rolang::ir::Phi>(module) == 0 &&
                report.passes[4].changed &&
                report.passes[4].name == "trivial-phi-elimination",
            "a Phi made trivial by proven control flow should be eliminated");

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
        require(report.passes.size() == 6 &&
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
    require(count_instructions<rolang::ir::Phi>(module) == 0,
            "the phi with one surviving incoming value should be eliminated");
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

const rolang::ir::Function& function_named(
    const rolang::ir::Module& module, const char* name) {
    for (const auto& function : module.functions)
        if (function.name == name) return function;
    throw std::runtime_error(std::string("missing IR function '") + name + "'");
}

void test_control_flow_propagation_across_stable_branch_merges() {
    auto unoptimized = lower_source(
        "def read(flag):\n"
        "    value = 17\n"
        "    if flag:\n"
        "        pass\n"
        "    else:\n"
        "        pass\n"
        "    return value\n"
        "print(read(True))\n");
    auto optimized = unoptimized;
    const auto report = optimize(optimized);
    require(report.passes[3].name == "control-flow-constant-propagation" &&
                report.passes[3].changed && report.passes[3].rewrites > 0,
            "control-flow propagation should report loads proven constant at a merge");
    require(count_variable_loads(function_named(optimized, "read"), "value") == 0,
            "a value unchanged along every branch should propagate past the merge");
    require_same_output(unoptimized, optimized);
    require(execute(optimized) == std::vector<std::string>{"17"},
            "safe branch-merge propagation should preserve function output");
}

void test_control_flow_propagation_rejects_ambiguous_merges() {
    for (const auto& source : std::vector<std::string>{
             "def choose(flag):\n"
             "    if flag:\n"
             "        value = 1\n"
             "    else:\n"
             "        value = 2\n"
             "    return value\n"
             "print(choose(True))\n",
             "def choose(flag, other):\n"
             "    if flag:\n"
             "        value = 1\n"
             "    else:\n"
             "        value = other\n"
             "    return value\n"
             "print(choose(True, 9))\n",
             "def choose(flag):\n"
             "    if flag:\n"
             "        value = 0.0\n"
             "    else:\n"
             "        value = -0.0\n"
             "    return value\n"
             "print(choose(False))\n"}) {
        auto unoptimized = lower_source(source);
        auto optimized = unoptimized;
        optimize(optimized);
        require(count_variable_loads(function_named(optimized, "choose"), "value") == 1,
                "differing or unknown predecessor values must not propagate at a merge");
        require_same_output(unoptimized, optimized);
    }
}

void test_control_flow_propagation_respects_branch_specific_values() {
    auto unoptimized = lower_source(
        "def choose(flag):\n"
        "    value = 5\n"
        "    if flag:\n"
        "        value = 7\n"
        "        selected = value\n"
        "    else:\n"
        "        selected = value\n"
        "    return selected\n"
        "print(choose(True))\n"
        "print(choose(False))\n");
    auto optimized = unoptimized;
    optimize(optimized);
    const auto& function = function_named(optimized, "choose");
    require(count_variable_loads(function, "value") == 0,
            "each branch-specific value should propagate where it is proven");
    require(count_variable_loads(function, "selected") == 1,
            "different branch values must remain unknown after their merge");
    require_same_output(unoptimized, optimized);
    require(execute(optimized) == std::vector<std::string>{"7", "5"},
            "branch-specific propagation should preserve both branch results");
}

void test_control_flow_propagation_handles_loop_fixed_points() {
    auto changing_unoptimized = lower_source(
        "def changing(limit):\n"
        "    value = 1\n"
        "    while limit:\n"
        "        value = 2\n"
        "        limit = 0\n"
        "    return value\n"
        "print(changing(1))\n");
    auto changing_optimized = changing_unoptimized;
    optimize(changing_optimized);
    require(count_variable_loads(
                function_named(changing_optimized, "changing"), "value") == 1,
            "a loop back-edge with a different value must block propagation after the loop");
    require_same_output(changing_unoptimized, changing_optimized);

    auto stable_unoptimized = lower_source(
        "def stable(limit):\n"
        "    value = 4\n"
        "    while limit:\n"
        "        limit = 0\n"
        "    return value\n"
        "print(stable(1))\n");
    auto stable_optimized = stable_unoptimized;
    optimize(stable_optimized);
    require(count_variable_loads(
                function_named(stable_optimized, "stable"), "value") == 0,
            "a loop-invariant value may propagate when entry and back-edge facts agree");
    require_same_output(stable_unoptimized, stable_optimized);
    require(execute(stable_optimized) == std::vector<std::string>{"4"},
            "loop-invariant propagation should preserve output");
}

void test_control_flow_propagation_handles_nested_merges() {
    auto unoptimized = lower_source(
        "def nested(first, second):\n"
        "    value = 9\n"
        "    if first:\n"
        "        if second:\n"
        "            pass\n"
        "        else:\n"
        "            pass\n"
        "    else:\n"
        "        pass\n"
        "    return value\n"
        "print(nested(True, False))\n");
    auto optimized = unoptimized;
    optimize(optimized);
    require(count_variable_loads(function_named(optimized, "nested"), "value") == 0,
            "constants should survive nested branches and multiple merge points");
    require_same_output(unoptimized, optimized);
}

void test_control_flow_propagation_ignores_unreachable_predecessors() {
    auto unoptimized = empty_module();
    auto& blocks = unoptimized.functions.front().blocks;
    blocks.front().terminator =
        rolang::ir::Terminator{rolang::ir::Branch{1}, {1, 1}};

    rolang::ir::BasicBlock reachable_store;
    reachable_store.id = 1;
    reachable_store.instructions = {
        {rolang::ir::Constant{{0, rolang::ir::ValueType::Int64}, std::int64_t{5}},
         {2, 1}},
        {rolang::ir::StoreVariable{"value", {0, rolang::ir::ValueType::Int64}},
         {2, 1}}};
    reachable_store.terminator =
        rolang::ir::Terminator{rolang::ir::Branch{3}, {2, 5}};
    blocks.push_back(std::move(reachable_store));

    rolang::ir::BasicBlock unreachable_store;
    unreachable_store.id = 2;
    unreachable_store.instructions = {
        {rolang::ir::Constant{{1, rolang::ir::ValueType::Int64}, std::int64_t{99}},
         {3, 1}},
        {rolang::ir::StoreVariable{"value", {1, rolang::ir::ValueType::Int64}},
         {3, 1}}};
    unreachable_store.terminator =
        rolang::ir::Terminator{rolang::ir::Branch{3}, {3, 5}};
    blocks.push_back(std::move(unreachable_store));

    rolang::ir::BasicBlock merge;
    merge.id = 3;
    merge.instructions = {
        {rolang::ir::LoadVariable{{2, rolang::ir::ValueType::Int64}, "value"}, {4, 1}},
        {rolang::ir::LoadVariable{{3, rolang::ir::ValueType::Function}, "print"}, {4, 7}},
        {rolang::ir::Call{{4, rolang::ir::ValueType::Null},
                          {3, rolang::ir::ValueType::Function},
                          {{2, rolang::ir::ValueType::Int64}}},
         {4, 1}}};
    merge.terminator = rolang::ir::Terminator{rolang::ir::Return{}, {4, 15}};
    blocks.push_back(std::move(merge));

    auto optimized = unoptimized;
    require_verified(optimized);
    rolang::ir::ControlFlowConstantPropagationPass pass;
    const auto result = pass.run(optimized);
    require(result.changed && result.rewrites == 1,
            "reachable facts should propagate despite a conflicting unreachable predecessor");
    require(!count_variable_loads(optimized.functions.front(), "value"),
            "loads must use only reachable predecessor facts");
    require_verified(optimized);
    require_same_output(unoptimized, optimized);
    require(execute(optimized) == std::vector<std::string>{"5"},
            "unreachable predecessor facts must not affect runtime behavior");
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

void test_dead_constants_and_make_function_are_removed() {
    auto module = empty_module();
    const rolang::ir::SourceLocation location{7, 9};
    auto& block = module.functions.front().blocks.front();
    block.instructions = {
        {rolang::ir::Constant{{0, rolang::ir::ValueType::Int64}, std::int64_t{10}},
         location},
        {rolang::ir::Constant{{1, rolang::ir::ValueType::Int64}, std::int64_t{20}},
         location}};
    block.terminator = rolang::ir::Terminator{
        rolang::ir::Return{rolang::ir::Value{1, rolang::ir::ValueType::Int64}}, location};

    const auto constant_result = eliminate_dead_code(module);
    require(constant_result.name == "dead-code-elimination" &&
                constant_result.changed && constant_result.rewrites == 1,
            "DCE should report the single unused constant removal");
    require(!has_result_id(module, 0) && has_result_id(module, 1),
            "DCE should remove only the unused constant and retain the returned constant");
    const auto& retained = module.functions.front().blocks.front().instructions.front();
    require(retained.source.line == location.line &&
                retained.source.column == location.column &&
                std::get<rolang::ir::Constant>(retained.data).result.id == 1,
            "DCE should preserve retained source locations and temporary IDs");

    auto function_module = empty_module();
    add_helper_function(function_module);
    function_module.functions.front().blocks.front().instructions.push_back(
        {rolang::ir::MakeFunction{{5, rolang::ir::ValueType::Function}, 1}, location});
    const auto function_result = eliminate_dead_code(function_module);
    require(function_result.changed && function_result.rewrites == 1 &&
                count_instructions<rolang::ir::MakeFunction>(function_module) == 0,
            "DCE should remove an unused MakeFunction result");
    require(function_module.functions.size() == 2 &&
                function_module.functions[1].id == 1 &&
                function_module.functions[1].blocks.front().id == 0,
            "DCE must not remove functions or alter function and block IDs");
}

void test_dead_phi_removal_reaches_a_fixed_point() {
    auto module = empty_module();
    auto& blocks = module.functions.front().blocks;
    blocks.front().instructions.push_back(
        {rolang::ir::Constant{{0, rolang::ir::ValueType::Int64}, std::int64_t{42}},
         {2, 3}});
    blocks.front().terminator =
        rolang::ir::Terminator{rolang::ir::Branch{1}, {2, 3}};
    rolang::ir::BasicBlock merge;
    merge.id = 1;
    merge.instructions.push_back(
        {rolang::ir::Phi{{1, rolang::ir::ValueType::Int64},
                         {{0, {0, rolang::ir::ValueType::Int64}}}},
         {4, 5}});
    merge.terminator = rolang::ir::Terminator{rolang::ir::Return{}, {4, 5}};
    blocks.push_back(std::move(merge));

    auto pipeline_module = module;
    const auto result = eliminate_dead_code(module);
    require(result.changed && result.rewrites == 2,
            "iterative DCE should remove the dead phi and its newly unused input constant");
    require(count_instructions<rolang::ir::Phi>(module) == 0 &&
                count_instructions<rolang::ir::Constant>(module) == 0,
            "dead phi chains should be eliminated to a fixed point");
    require(module.functions.front().blocks.size() == 2 &&
                module.functions.front().blocks[0].id == 0 &&
                module.functions.front().blocks[1].id == 1 &&
                std::holds_alternative<rolang::ir::Branch>(
                    module.functions.front().blocks[0].terminator->data),
            "DCE must preserve terminators, CFG structure, and block IDs");

    auto pipeline = rolang::ir::make_optimization_pipeline();
    const auto report = pipeline.run_verified(pipeline_module);
    require(report.passes.size() == 6 &&
                report.passes[4].name == "trivial-phi-elimination" &&
                report.passes[4].rewrites == 1 &&
                report.passes[5].name == "dead-code-elimination" &&
                report.passes[5].changed && report.passes[5].rewrites == 1,
            "PassManager should report the Phi and newly dead constant rewrites accurately");
}

void test_trivial_phi_replacement_covers_uses_and_preserves_execution() {
    auto module = empty_module();
    rolang::ir::Function helper;
    helper.id = 1;
    helper.name = "identity";
    helper.parameters = {"argument"};
    helper.blocks.push_back(
        {0,
         {{rolang::ir::LoadVariable{{0, rolang::ir::ValueType::Dynamic}, "argument"},
           {1, 1}}},
         rolang::ir::Terminator{
             rolang::ir::Return{
                 rolang::ir::Value{0, rolang::ir::ValueType::Dynamic}},
             {1, 10}}});
    module.functions.push_back(std::move(helper));

    const auto value = [](rolang::ir::TemporaryId id, rolang::ir::ValueType type) {
        return rolang::ir::Value{id, type};
    };
    auto& blocks = module.functions.front().blocks;
    blocks.front().instructions = {
        {rolang::ir::Constant{value(0, rolang::ir::ValueType::Int64),
                              std::int64_t{42}},
         {1, 1}},
        {rolang::ir::Constant{value(1, rolang::ir::ValueType::Boolean), true},
         {1, 5}},
        {rolang::ir::MakeFunction{value(2, rolang::ir::ValueType::Function), 1},
         {1, 10}},
        {rolang::ir::Constant{value(3, rolang::ir::ValueType::Int64),
                              std::int64_t{99}},
         {1, 20}}};
    blocks.front().terminator = rolang::ir::Terminator{
        rolang::ir::BranchTruthy{value(1, rolang::ir::ValueType::Boolean), 1, 2},
        {1, 30}};

    rolang::ir::BasicBlock first_predecessor;
    first_predecessor.id = 1;
    first_predecessor.terminator =
        rolang::ir::Terminator{rolang::ir::Branch{3}, {2, 1}};
    blocks.push_back(std::move(first_predecessor));
    rolang::ir::BasicBlock second_predecessor;
    second_predecessor.id = 2;
    second_predecessor.terminator =
        rolang::ir::Terminator{rolang::ir::Branch{3}, {3, 1}};
    blocks.push_back(std::move(second_predecessor));

    rolang::ir::BasicBlock merge;
    merge.id = 3;
    merge.instructions = {
        {rolang::ir::Phi{value(5, rolang::ir::ValueType::Int64),
                         {{1, value(0, rolang::ir::ValueType::Int64)},
                          {2, value(0, rolang::ir::ValueType::Int64)}}},
         {10, 2}},
        {rolang::ir::Phi{value(6, rolang::ir::ValueType::Function),
                         {{1, value(2, rolang::ir::ValueType::Function)},
                          {2, value(2, rolang::ir::ValueType::Function)}}},
         {10, 5}},
        {rolang::ir::StoreVariable{"stored", value(5, rolang::ir::ValueType::Int64)},
         {11, 1}},
        {rolang::ir::UnaryOperation{value(7, rolang::ir::ValueType::Int64), "-",
                                    value(5, rolang::ir::ValueType::Int64)},
         {12, 1}},
        {rolang::ir::BinaryOperation{value(8, rolang::ir::ValueType::Int64), "+",
                                     value(5, rolang::ir::ValueType::Int64),
                                     value(0, rolang::ir::ValueType::Int64)},
         {13, 1}},
        {rolang::ir::Truthiness{value(9, rolang::ir::ValueType::Boolean),
                                value(5, rolang::ir::ValueType::Int64)},
         {14, 1}},
        {rolang::ir::Call{value(10, rolang::ir::ValueType::Int64),
                          value(6, rolang::ir::ValueType::Function),
                          {value(5, rolang::ir::ValueType::Int64)}},
         {15, 1}},
        {rolang::ir::LoadVariable{value(11, rolang::ir::ValueType::Function), "print"},
         {16, 1}},
        {rolang::ir::Call{value(12, rolang::ir::ValueType::Null),
                          value(11, rolang::ir::ValueType::Function),
                          {value(5, rolang::ir::ValueType::Int64)}},
         {17, 1}}};
    merge.terminator = rolang::ir::Terminator{
        rolang::ir::BranchTruthy{value(5, rolang::ir::ValueType::Int64), 4, 5},
        {18, 1}};
    blocks.push_back(std::move(merge));

    rolang::ir::BasicBlock return_block;
    return_block.id = 4;
    return_block.instructions.push_back(
        {rolang::ir::Phi{value(13, rolang::ir::ValueType::Int64),
                         {{3, value(5, rolang::ir::ValueType::Int64)},
                          {5, value(3, rolang::ir::ValueType::Int64)}}},
         {20, 1}});
    return_block.terminator = rolang::ir::Terminator{
        rolang::ir::Return{value(5, rolang::ir::ValueType::Int64)}, {21, 1}};
    blocks.push_back(std::move(return_block));

    rolang::ir::BasicBlock alternate;
    alternate.id = 5;
    alternate.terminator = rolang::ir::Terminator{rolang::ir::Branch{4}, {22, 1}};
    blocks.push_back(std::move(alternate));

    auto unoptimized = module;
    require_verified(module);
    rolang::ir::TrivialPhiEliminationPass pass;
    const auto result = pass.run(module);
    require(result.name == "trivial-phi-elimination" && result.changed &&
                result.rewrites == 2,
            "identical incoming SSA values should eliminate both trivial phis");
    require(!has_result_id(module, 5) && !has_result_id(module, 6) &&
                has_result_id(module, 0) && has_result_id(module, 13),
            "Phi elimination must preserve unrelated SSA definitions and IDs");

    const auto& rewritten = module.functions.front();
    const auto& rewritten_merge = rewritten.blocks[3];
    require(rewritten_merge.instructions.size() == 7 &&
                std::holds_alternative<rolang::ir::StoreVariable>(
                    rewritten_merge.instructions[0].data) &&
                std::holds_alternative<rolang::ir::UnaryOperation>(
                    rewritten_merge.instructions[1].data) &&
                std::holds_alternative<rolang::ir::BinaryOperation>(
                    rewritten_merge.instructions[2].data),
            "Phi elimination must preserve the order of retained instructions");
    require(std::get<rolang::ir::StoreVariable>(
                rewritten_merge.instructions[0].data).source.id == 0 &&
                std::get<rolang::ir::UnaryOperation>(
                    rewritten_merge.instructions[1].data).operand.id == 0,
            "Phi results should be replaced in StoreVariable and unary operands");
    const auto& binary = std::get<rolang::ir::BinaryOperation>(
        rewritten_merge.instructions[2].data);
    require(binary.left.id == 0 && binary.right.id == 0 &&
                std::get<rolang::ir::Truthiness>(
                    rewritten_merge.instructions[3].data).operand.id == 0,
            "Phi results should be replaced in both binary operands and Truthiness");
    const auto& call = std::get<rolang::ir::Call>(
        rewritten_merge.instructions[4].data);
    require(call.callee.id == 2 && call.arguments.size() == 1 &&
                call.arguments.front().id == 0,
            "Phi results should be replaced in Call callee and argument operands");
    require(rewritten_merge.instructions[0].source.line == 11 &&
                rewritten_merge.instructions[0].source.column == 1 &&
                rewritten_merge.terminator->source.line == 18 &&
                rewritten_merge.terminator->source.column == 1,
            "Phi elimination must preserve retained instruction and terminator locations");
    const auto& remaining_phi = std::get<rolang::ir::Phi>(
        rewritten.blocks[4].instructions.front().data);
    require(remaining_phi.incoming[0].second.id == 0 &&
                remaining_phi.incoming[1].second.id == 3 &&
                rewritten.blocks[4].terminator.has_value() &&
                std::get<rolang::ir::Return>(
                    rewritten.blocks[4].terminator->data).value->id == 0 &&
                std::get<rolang::ir::BranchTruthy>(
                    rewritten_merge.terminator->data).condition.id == 0,
            "Phi results should be replaced in Phi inputs, Return, and BranchTruthy");
    require_verified(module);
    require_same_output(unoptimized, module);
    require(execute(module) == std::vector<std::string>{"42"},
            "eliminating trivial phis must preserve call side effects and output");
}

void test_self_referential_loop_phi_requires_external_value() {
    auto unoptimized = empty_module();
    auto& blocks = unoptimized.functions.front().blocks;
    blocks.front().instructions = {
        {rolang::ir::Constant{{0, rolang::ir::ValueType::Int64}, std::int64_t{7}},
         {1, 1}},
        {rolang::ir::Constant{{1, rolang::ir::ValueType::Boolean}, false}, {1, 5}}};
    blocks.front().terminator =
        rolang::ir::Terminator{rolang::ir::Branch{1}, {1, 10}};
    rolang::ir::BasicBlock header;
    header.id = 1;
    header.instructions.push_back(
        {rolang::ir::Phi{{2, rolang::ir::ValueType::Int64},
                         {{0, {0, rolang::ir::ValueType::Int64}},
                          {2, {2, rolang::ir::ValueType::Int64}}}},
         {2, 1}});
    header.terminator = rolang::ir::Terminator{
        rolang::ir::BranchTruthy{{1, rolang::ir::ValueType::Boolean}, 2, 3}, {2, 5}};
    blocks.push_back(std::move(header));
    rolang::ir::BasicBlock body;
    body.id = 2;
    body.terminator = rolang::ir::Terminator{rolang::ir::Branch{1}, {3, 1}};
    blocks.push_back(std::move(body));
    rolang::ir::BasicBlock exit;
    exit.id = 3;
    exit.instructions = {
        {rolang::ir::LoadVariable{{3, rolang::ir::ValueType::Function}, "print"}, {4, 1}},
        {rolang::ir::Call{{4, rolang::ir::ValueType::Null},
                          {3, rolang::ir::ValueType::Function},
                          {{2, rolang::ir::ValueType::Int64}}},
         {4, 5}}};
    exit.terminator = rolang::ir::Terminator{
        rolang::ir::Return{rolang::ir::Value{2, rolang::ir::ValueType::Int64}},
        {4, 10}};
    blocks.push_back(std::move(exit));

    auto optimized = unoptimized;
    require_verified(optimized);
    rolang::ir::TrivialPhiEliminationPass pass;
    const auto result = pass.run(optimized);
    require(result.changed && result.rewrites == 1 &&
                count_instructions<rolang::ir::Phi>(optimized) == 0,
            "a self-referential loop phi with one external value should be eliminated");
    require_verified(optimized);
    require_same_output(unoptimized, optimized);
    require(execute(optimized) == std::vector<std::string>{"7"},
            "self-referential phi elimination should preserve loop output");
}

void test_multiple_dependent_trivial_phis_are_eliminated() {
    auto unoptimized = empty_module();
    const auto value = [](rolang::ir::TemporaryId id, rolang::ir::ValueType type) {
        return rolang::ir::Value{id, type};
    };
    auto& blocks = unoptimized.functions.front().blocks;
    blocks.front().instructions = {
        {rolang::ir::Constant{value(0, rolang::ir::ValueType::Int64),
                              std::int64_t{5}},
         {1, 1}},
        {rolang::ir::Constant{value(1, rolang::ir::ValueType::Boolean), true},
         {1, 5}}};
    blocks.front().terminator = rolang::ir::Terminator{
        rolang::ir::BranchTruthy{value(1, rolang::ir::ValueType::Boolean), 1, 2},
        {1, 10}};
    rolang::ir::BasicBlock first;
    first.id = 1;
    first.terminator = rolang::ir::Terminator{rolang::ir::Branch{3}, {2, 1}};
    blocks.push_back(std::move(first));
    rolang::ir::BasicBlock second;
    second.id = 2;
    second.terminator = rolang::ir::Terminator{rolang::ir::Branch{3}, {3, 1}};
    blocks.push_back(std::move(second));
    rolang::ir::BasicBlock first_merge;
    first_merge.id = 3;
    first_merge.instructions.push_back(
        {rolang::ir::Phi{value(2, rolang::ir::ValueType::Int64),
                         {{1, value(0, rolang::ir::ValueType::Int64)},
                          {2, value(0, rolang::ir::ValueType::Int64)}}},
         {4, 1}});
    first_merge.terminator =
        rolang::ir::Terminator{rolang::ir::Branch{4}, {4, 5}};
    blocks.push_back(std::move(first_merge));
    rolang::ir::BasicBlock second_merge;
    second_merge.id = 4;
    second_merge.instructions = {
        {rolang::ir::Phi{value(3, rolang::ir::ValueType::Int64),
                         {{3, value(2, rolang::ir::ValueType::Int64)}}},
         {5, 1}},
        {rolang::ir::LoadVariable{value(4, rolang::ir::ValueType::Function), "print"},
         {5, 5}},
        {rolang::ir::Call{value(5, rolang::ir::ValueType::Null),
                          value(4, rolang::ir::ValueType::Function),
                          {value(3, rolang::ir::ValueType::Int64)}},
         {5, 10}}};
    second_merge.terminator = rolang::ir::Terminator{
        rolang::ir::Return{value(3, rolang::ir::ValueType::Int64)}, {5, 20}};
    blocks.push_back(std::move(second_merge));

    auto optimized = unoptimized;
    require_verified(optimized);
    rolang::ir::TrivialPhiEliminationPass pass;
    const auto result = pass.run(optimized);
    require(result.changed && result.rewrites == 2 &&
                count_instructions<rolang::ir::Phi>(optimized) == 0,
            "dependent trivial phis should be eliminated until no opportunities remain");
    require_verified(optimized);
    require_same_output(unoptimized, optimized);
    require(execute(optimized) == std::vector<std::string>{"5"},
            "dependent phi replacement should preserve output");
}

void test_nontrivial_phis_and_unresolved_cycles_remain() {
    auto differing = empty_module();
    auto& blocks = differing.functions.front().blocks;
    blocks.front().instructions = {
        {rolang::ir::Constant{{0, rolang::ir::ValueType::Int64}, std::int64_t{10}},
         {1, 1}},
        {rolang::ir::Constant{{1, rolang::ir::ValueType::Int64}, std::int64_t{10}},
         {1, 5}},
        {rolang::ir::Constant{{2, rolang::ir::ValueType::Boolean}, true}, {1, 10}}};
    blocks.front().terminator = rolang::ir::Terminator{
        rolang::ir::BranchTruthy{{2, rolang::ir::ValueType::Boolean}, 1, 2}, {1, 15}};
    rolang::ir::BasicBlock first;
    first.id = 1;
    first.terminator = rolang::ir::Terminator{rolang::ir::Branch{3}, {2, 1}};
    blocks.push_back(std::move(first));
    rolang::ir::BasicBlock second;
    second.id = 2;
    second.terminator = rolang::ir::Terminator{rolang::ir::Branch{3}, {3, 1}};
    blocks.push_back(std::move(second));
    rolang::ir::BasicBlock merge;
    merge.id = 3;
    merge.instructions.push_back(
        {rolang::ir::Phi{{3, rolang::ir::ValueType::Int64},
                         {{1, {0, rolang::ir::ValueType::Int64}},
                          {2, {1, rolang::ir::ValueType::Int64}}}},
         {4, 1}});
    merge.terminator = rolang::ir::Terminator{
        rolang::ir::Return{rolang::ir::Value{3, rolang::ir::ValueType::Int64}},
        {4, 5}};
    blocks.push_back(std::move(merge));

    require_verified(differing);
    rolang::ir::TrivialPhiEliminationPass pass;
    const auto different_result = pass.run(differing);
    require(!different_result.changed && different_result.rewrites == 0 &&
                count_instructions<rolang::ir::Phi>(differing) == 1,
            "different incoming SSA values must not be treated as equivalent constants");

    auto incompatible = empty_module();
    incompatible.functions.front().blocks.front().instructions = {
        {rolang::ir::Constant{{0, rolang::ir::ValueType::Int64}, std::int64_t{1}},
         {1, 1}},
        {rolang::ir::Phi{{1, rolang::ir::ValueType::Int64},
                         {{0, {0, rolang::ir::ValueType::Float64}}}},
         {1, 5}}};
    incompatible.functions.front().blocks.front().terminator =
        rolang::ir::Terminator{rolang::ir::Branch{0}, {1, 10}};
    const auto incompatible_result = pass.run(incompatible);
    require(!incompatible_result.changed && incompatible_result.rewrites == 0 &&
                count_instructions<rolang::ir::Phi>(incompatible) == 1,
            "incompatible Phi input types must not be simplified");

    auto no_external = empty_module();
    auto& cycle_blocks = no_external.functions.front().blocks;
    cycle_blocks.front().instructions.push_back(
        {rolang::ir::Phi{{0, rolang::ir::ValueType::Int64},
                         {{0, {0, rolang::ir::ValueType::Int64}}}},
         {1, 1}});
    cycle_blocks.front().terminator =
        rolang::ir::Terminator{rolang::ir::Branch{0}, {1, 5}};
    require_verified(no_external);
    auto unoptimized_no_external = no_external;
    auto optimized_no_external = no_external;
    const auto no_external_result = pass.run(optimized_no_external);
    require(!no_external_result.changed && no_external_result.rewrites == 0 &&
                count_instructions<rolang::ir::Phi>(optimized_no_external) == 1,
            "a Phi with only self-referential incoming values must remain");
    require_runtime_error(unoptimized_no_external, optimized_no_external,
                          "phi instruction has no predecessor block");
}

void test_mutually_recursive_phis_are_not_eliminated() {
    auto module = empty_module();
    module.functions.front().blocks.front().terminator =
        rolang::ir::Terminator{rolang::ir::Return{}, {1, 1}};
    rolang::ir::BasicBlock first;
    first.id = 1;
    first.instructions.push_back(
        {rolang::ir::Phi{{0, rolang::ir::ValueType::Int64},
                         {{2, {1, rolang::ir::ValueType::Int64}}}},
         {2, 1}});
    first.terminator = rolang::ir::Terminator{rolang::ir::Branch{2}, {2, 5}};
    module.functions.front().blocks.push_back(std::move(first));
    rolang::ir::BasicBlock second;
    second.id = 2;
    second.instructions.push_back(
        {rolang::ir::Phi{{1, rolang::ir::ValueType::Int64},
                         {{1, {0, rolang::ir::ValueType::Int64}}}},
         {3, 1}});
    second.terminator = rolang::ir::Terminator{rolang::ir::Branch{1}, {3, 5}};
    module.functions.front().blocks.push_back(std::move(second));

    require_verified(module);
    rolang::ir::TrivialPhiEliminationPass pass;
    const auto result = pass.run(module);
    require(!result.changed && result.rewrites == 0 &&
                count_instructions<rolang::ir::Phi>(module) == 2,
            "mutually recursive Phi values without an external value must remain");
    require_verified(module);
}

void test_dce_counts_all_uses_and_preserves_conservative_instructions() {
    auto module = empty_module();
    add_helper_function(module);
    auto& entry = module.functions.front().blocks.front();
    const rolang::ir::SourceLocation location{3, 4};
    const auto value = [](rolang::ir::TemporaryId id, rolang::ir::ValueType type) {
        return rolang::ir::Value{id, type};
    };
    entry.instructions = {
        {rolang::ir::Constant{value(0, rolang::ir::ValueType::Int64), std::int64_t{10}},
         location},
        {rolang::ir::StoreVariable{"stored", value(0, rolang::ir::ValueType::Int64)},
         location},
        {rolang::ir::LoadVariable{value(2, rolang::ir::ValueType::Dynamic), "missing"},
         location},
        {rolang::ir::Constant{value(3, rolang::ir::ValueType::Int64), std::int64_t{3}},
         location},
        {rolang::ir::UnaryOperation{value(4, rolang::ir::ValueType::Int64), "-",
                                    value(3, rolang::ir::ValueType::Int64)},
         location},
        {rolang::ir::Constant{value(5, rolang::ir::ValueType::Int64), std::int64_t{4}},
         location},
        {rolang::ir::BinaryOperation{value(6, rolang::ir::ValueType::Int64), "+",
                                     value(3, rolang::ir::ValueType::Int64),
                                     value(5, rolang::ir::ValueType::Int64)},
         location},
        {rolang::ir::Truthiness{value(7, rolang::ir::ValueType::Boolean),
                                value(3, rolang::ir::ValueType::Int64)},
         location},
        {rolang::ir::LoadVariable{value(8, rolang::ir::ValueType::Function), "print"},
         location},
        {rolang::ir::Call{value(9, rolang::ir::ValueType::Null),
                          value(8, rolang::ir::ValueType::Function),
                          {value(0, rolang::ir::ValueType::Int64)}},
         location},
        {rolang::ir::MakeFunction{value(10, rolang::ir::ValueType::Function), 1},
         location},
        {rolang::ir::Call{value(11, rolang::ir::ValueType::Null),
                          value(10, rolang::ir::ValueType::Function), {}},
         location},
        {rolang::ir::Constant{value(12, rolang::ir::ValueType::Int64), std::int64_t{99}},
         location},
        {rolang::ir::Constant{value(13, rolang::ir::ValueType::Boolean), true}, location}};
    entry.terminator = rolang::ir::Terminator{
        rolang::ir::BranchTruthy{value(13, rolang::ir::ValueType::Boolean), 1, 2},
        location};

    rolang::ir::BasicBlock phi_block;
    phi_block.id = 1;
    phi_block.instructions.push_back(
        {rolang::ir::Phi{value(14, rolang::ir::ValueType::Int64),
                         {{0, value(0, rolang::ir::ValueType::Int64)}}},
         location});
    phi_block.terminator = rolang::ir::Terminator{
        rolang::ir::Return{value(14, rolang::ir::ValueType::Int64)}, location};
    rolang::ir::BasicBlock return_block;
    return_block.id = 2;
    return_block.terminator = rolang::ir::Terminator{
        rolang::ir::Return{value(12, rolang::ir::ValueType::Int64)}, location};
    module.functions.front().blocks.push_back(std::move(phi_block));
    module.functions.front().blocks.push_back(std::move(return_block));

    const auto result = eliminate_dead_code(module);
    require(!result.changed && result.rewrites == 0,
            "all values used by instructions, phi edges, or terminators must be retained");
    require(has_result_id(module, 0) && has_result_id(module, 3) &&
                has_result_id(module, 5) && has_result_id(module, 12) &&
                has_result_id(module, 13) && has_result_id(module, 14),
            "DCE must count Store, operation, call, phi, Return, and branch uses");
    require(count_instructions<rolang::ir::LoadVariable>(module) == 2 &&
                count_instructions<rolang::ir::UnaryOperation>(module) == 1 &&
                count_instructions<rolang::ir::BinaryOperation>(module) == 1 &&
                count_instructions<rolang::ir::Truthiness>(module) == 1 &&
                count_instructions<rolang::ir::StoreVariable>(module) == 1 &&
                count_instructions<rolang::ir::Call>(module) == 2,
            "DCE must preserve loads, operations, truthiness, stores, and calls");
    require(count_instructions<rolang::ir::Phi>(module) == 1 &&
                count_instructions<rolang::ir::MakeFunction>(module) == 1,
            "DCE must retain used phi and MakeFunction results");
}

void test_unused_arithmetic_errors_and_execution_are_preserved() {
    auto error_module = empty_module();
    auto& block = error_module.functions.front().blocks.front();
    block.instructions = {
        {rolang::ir::Constant{{0, rolang::ir::ValueType::Int64}, std::int64_t{1}}, {1, 1}},
        {rolang::ir::Constant{{1, rolang::ir::ValueType::Int64}, std::int64_t{0}}, {1, 5}},
        {rolang::ir::BinaryOperation{{2, rolang::ir::ValueType::Int64}, "//",
                                     {0, rolang::ir::ValueType::Int64},
                                     {1, rolang::ir::ValueType::Int64}},
         {1, 3}}};
    auto optimized_error_module = error_module;
    auto pipeline = rolang::ir::make_optimization_pipeline();
    const auto report = pipeline.run_verified(optimized_error_module);
    require(report.passes.size() == 6 &&
                report.passes[5].name == "dead-code-elimination" &&
                report.passes[5].changed == false,
            "pipeline should report the DCE pass without removing unused trapping arithmetic");
    require_runtime_error(error_module, optimized_error_module, "division by zero");
    require(count_instructions<rolang::ir::BinaryOperation>(optimized_error_module) == 1,
            "unused arithmetic must remain executable so its runtime error is observable");

    auto unoptimized = lower_source("print(1 + 2, \"same\")\n");
    auto optimized = unoptimized;
    optimize(optimized);
    require_same_output(unoptimized, optimized);
    require(execute(optimized) == std::vector<std::string>{"3 same"},
            "optimized and unoptimized IR should produce identical output");
}

class InvalidatingPass final : public rolang::ir::OptimizationPass {
public:
    explicit InvalidatingPass(std::size_t& runs) : runs_(runs) {}

    rolang::ir::PassResult run(rolang::ir::Module& module) override {
        ++runs_;
        auto& terminator = module.functions.front().blocks.front().terminator;
        terminator = rolang::ir::Terminator{
            rolang::ir::Branch{999}, rolang::ir::SourceLocation{}};
        return {"test-invalid-pass", true, 1};
    }

private:
    std::size_t& runs_;
};

class ProbePass final : public rolang::ir::OptimizationPass {
public:
    explicit ProbePass(std::size_t& runs) : runs_(runs) {}

    rolang::ir::PassResult run(rolang::ir::Module&) override {
        ++runs_;
        return {"test-probe-pass", false, 0};
    }

private:
    std::size_t& runs_;
};

class ValidMetadataPass final : public rolang::ir::OptimizationPass {
public:
    ValidMetadataPass(std::string name, std::string suffix, std::size_t rewrites,
                      std::size_t& runs)
        : name_(std::move(name)), suffix_(std::move(suffix)), rewrites_(rewrites),
          runs_(runs) {}

    rolang::ir::PassResult run(rolang::ir::Module& module) override {
        ++runs_;
        if (runs_ == 1) {
            module.source_name += suffix_;
            return {name_, true, rewrites_};
        }
        return {name_, false, 0};
    }

private:
    std::string name_;
    std::string suffix_;
    std::size_t rewrites_;
    std::size_t& runs_;
};

void test_pass_manager_verifies_after_each_pass_and_stops() {
    auto module = lower_source("pass\n");
    std::size_t invalid_pass_runs = 0;
    std::size_t later_pass_runs = 0;
    rolang::ir::PassManager manager;
    manager.add(std::make_unique<InvalidatingPass>(invalid_pass_runs));
    manager.add(std::make_unique<ProbePass>(later_pass_runs));
    try {
        (void)manager.run(module);
    } catch (const std::exception& error) {
        const std::string message = error.what();
        require(message.find("optimized IR verification failed after pass 'test-invalid-pass'") !=
                    std::string::npos,
                "diagnostic should identify the pass that introduced invalid IR");
        require(message.find("IR verification error in function @<module>#0 bb0") !=
                    std::string::npos &&
                    message.find("branch target bb999 does not exist") != std::string::npos,
                "diagnostic should include verifier reason and function/block context");
        require(invalid_pass_runs == 1 && later_pass_runs == 0,
                "PassManager must stop before executing a pass after invalid IR is produced");
        return;
    }
    throw std::runtime_error("PassManager accepted invalid IR produced by an optimization pass");
}

void test_valid_custom_passes_converge_and_accumulate_rewrites() {
    auto module = lower_source("pass\n");
    std::size_t first_runs = 0;
    std::size_t second_runs = 0;
    rolang::ir::PassManager manager;
    manager.add(std::make_unique<ValidMetadataPass>(
        "test-first-valid-pass", ".first", 2, first_runs));
    manager.add(std::make_unique<ValidMetadataPass>(
        "test-second-valid-pass", ".second", 3, second_runs));

    const auto report = manager.run_verified(module);
    require(first_runs == 2 && second_runs == 2,
            "both valid passes should run in each of the two optimization iterations");
    require(report.passes.size() == 2 &&
                report.passes[0].name == "test-first-valid-pass" &&
                report.passes[0].changed && report.passes[0].rewrites == 2 &&
                report.passes[1].name == "test-second-valid-pass" &&
                report.passes[1].changed && report.passes[1].rewrites == 3,
            "PassManager should preserve names and accumulate rewrite counts accurately");
    require(module.source_name == "optimizer_test.rol.first.second",
            "valid passes should execute in their configured order");
    require_verified(module);
}

void test_run_verified_rejects_invalid_input_before_running_passes() {
    auto module = lower_source("while True:\n    pass\n");
    bool invalidated = false;
    for (auto& block : module.functions.front().blocks) {
        if (!block.terminator) continue;
        if (auto* branch = std::get_if<rolang::ir::Branch>(&block.terminator->data)) {
            branch->target = 999;
            invalidated = true;
            break;
        }
    }
    require(invalidated, "test input should contain a branch to invalidate");

    std::size_t pass_runs = 0;
    rolang::ir::PassManager manager;
    manager.add(std::make_unique<ProbePass>(pass_runs));
    try {
        (void)manager.run_verified(module);
    } catch (const std::exception& error) {
        require(std::string(error.what()).find("IR verification failed before optimization") !=
                    std::string::npos &&
                    std::string(error.what()).find("branch target bb999 does not exist") !=
                        std::string::npos,
                "run_verified should report invalid input before optimization");
        require(pass_runs == 0,
                "run_verified must not execute a pass when input IR is invalid");
        return;
    }
    throw std::runtime_error("run_verified accepted invalid input IR");
}

void test_normal_pipeline_still_verifies_successfully() {
    auto module = lower_source("print(1 + 2)\n");
    const auto report = optimize(module);
    require(report.passes.size() == 6 &&
                report.passes[4].name == "trivial-phi-elimination" &&
                report.passes.back().name == "dead-code-elimination",
            "normal optimization pipeline should retain its expected pass order");
    require_verified(module);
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
        test_control_flow_propagation_across_stable_branch_merges();
        test_control_flow_propagation_rejects_ambiguous_merges();
        test_control_flow_propagation_respects_branch_specific_values();
        test_control_flow_propagation_handles_loop_fixed_points();
        test_control_flow_propagation_handles_nested_merges();
        test_control_flow_propagation_ignores_unreachable_predecessors();
        test_runtime_errors_are_not_folded_away();
        test_dead_constants_and_make_function_are_removed();
        test_dead_phi_removal_reaches_a_fixed_point();
        test_trivial_phi_replacement_covers_uses_and_preserves_execution();
        test_self_referential_loop_phi_requires_external_value();
        test_multiple_dependent_trivial_phis_are_eliminated();
        test_nontrivial_phis_and_unresolved_cycles_remain();
        test_mutually_recursive_phis_are_not_eliminated();
        test_dce_counts_all_uses_and_preserves_conservative_instructions();
        test_unused_arithmetic_errors_and_execution_are_preserved();
        test_pass_manager_verifies_after_each_pass_and_stops();
        test_valid_custom_passes_converge_and_accumulate_rewrites();
        test_run_verified_rejects_invalid_input_before_running_passes();
        test_normal_pipeline_still_verifies_successfully();
    } catch (const std::exception& error) {
        std::cerr << "IR optimizer test failure: " << error.what() << '\n';
        return 1;
    }
    std::cout << "IR optimizer tests passed\n";
    return 0;
}
