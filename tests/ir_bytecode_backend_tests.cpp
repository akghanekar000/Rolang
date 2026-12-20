#include "backend.hpp"
#include "ir/ir.hpp"
#include "ir/ir_bytecode_backend.hpp"
#include "ir/ir_interpreter.hpp"
#include "ir/ir_optimizer.hpp"
#include "ir/ir_pipeline.hpp"
#include "ir/ir_verifier.hpp"
#include "semantic/semantic_analyzer.hpp"

#include <algorithm>
#include <cstddef>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using rolang::ir::Module;

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

struct Execution {
    std::vector<std::string> output;
    std::string error;
};

Execution run_vm(const rolang::Code& code) {
    rolang::VM vm(false);
    try {
        vm.run(code);
    } catch (const std::exception& error) {
        return {vm.output(), error.what()};
    }
    return {vm.output(), {}};
}

Execution run_ir(const Module& module) {
    rolang::ir::Interpreter interpreter({1'000'000, 128, false});
    try {
        interpreter.run(module);
    } catch (const std::exception& error) {
        return {interpreter.output(), error.what()};
    }
    return {interpreter.output(), {}};
}

Execution run_ast(const rolang::Node& tree) {
    return run_vm(rolang::compile(tree));
}

Module lower_source(const rolang::Node& tree) {
    rolang::semantics::AnalysisOptions options;
    options.source_name = "ir_bytecode_backend_test.rol";
    const auto analysis =
        rolang::semantics::SemanticAnalyzer{}.analyze(tree, options);
    if (analysis.has_errors()) {
        const auto& diagnostic = analysis.diagnostics.front();
        throw std::runtime_error(
            "test source failed semantic analysis at " +
            std::to_string(diagnostic.location.line) + ":" +
            std::to_string(diagnostic.location.column) + ": " +
            diagnostic.message);
    }
    Module module = rolang::ir::lower(tree, analysis, options.source_name);
    const auto diagnostics = rolang::ir::verify(module);
    if (!diagnostics.empty())
        throw std::runtime_error("test IR failed verification: " +
                                 rolang::ir::format_diagnostic(diagnostics.front()));
    return module;
}

void require_same_success(const Execution& expected, const Execution& actual,
                          const std::string& context) {
    require(expected.error.empty(), context + ": expected execution failed: " +
                                        expected.error);
    require(actual.error.empty(), context + ": execution failed: " + actual.error);
    require(expected.output == actual.output,
            context + ": output differed between execution paths");
}

void require_same_failure(const Execution& expected, const Execution& actual,
                          const std::string& message, const std::string& context) {
    require(!expected.error.empty(), context + ": expected path unexpectedly succeeded");
    require(!actual.error.empty(), context + ": path unexpectedly succeeded");
    require(expected.error.find(message) != std::string::npos,
            context + ": expected error containing '" + message + "', got '" +
                expected.error + "'");
    require(actual.error.find(message) != std::string::npos,
            context + ": expected error containing '" + message + "', got '" +
                actual.error + "'");
    require(expected.output == actual.output,
            context + ": output before failure differed between execution paths");
}

void compare_source_paths(const std::string& source, bool optimize) {
    const std::string context = "source differential: " + source;
    const rolang::Node tree = rolang::parse(rolang::tokenize(source));
    const Execution ast = run_ast(tree);
    Module module = lower_source(tree);
    const Execution interpreted = run_ir(module);
    const Execution generated = run_vm(rolang::ir::lower_to_bytecode(module));
    require_same_success(ast, interpreted, context + " (AST VM versus direct IR)");
    require_same_success(ast, generated, context + " (AST VM versus IR bytecode VM)");

    if (optimize) {
        Module optimized = module;
        auto pipeline = rolang::ir::make_optimization_pipeline();
        (void)pipeline.run_verified(optimized);
        const Execution optimized_ir = run_ir(optimized);
        const Execution optimized_vm =
            run_vm(rolang::ir::lower_to_bytecode(optimized));
        require_same_success(ast, optimized_ir,
                             context + " (AST VM versus optimized IR)");
        require_same_success(ast, optimized_vm,
                             context + " (AST VM versus optimized IR bytecode VM)");
    }
}

void compare_failure_paths(const std::string& source, const std::string& message) {
    const rolang::Node tree = rolang::parse(rolang::tokenize(source));
    const Execution ast = run_ast(tree);
    Module module = lower_source(tree);
    const Execution interpreted = run_ir(module);
    const Execution generated = run_vm(rolang::ir::lower_to_bytecode(module));
    require_same_failure(ast, interpreted, message, "AST VM versus direct IR");
    require_same_failure(ast, generated, message, "AST VM versus IR bytecode VM");
    const auto last_newline = source.find_last_not_of('\n');
    const std::size_t expected_line =
        last_newline == std::string::npos
            ? 1
            : static_cast<std::size_t>(
                  std::count(source.begin(), source.begin() +
                                                 static_cast<std::ptrdiff_t>(last_newline + 1),
                             '\n')) + 1;
    const std::string line_marker = std::to_string(expected_line) + ":";
    require(ast.error.find(line_marker) != std::string::npos &&
                interpreted.error.find(line_marker) != std::string::npos &&
                generated.error.find(line_marker) != std::string::npos,
            "runtime failures should retain source line and column information");

    Module optimized = module;
    auto pipeline = rolang::ir::make_optimization_pipeline();
    (void)pipeline.run_verified(optimized);
    const Execution optimized_ir = run_ir(optimized);
    const Execution optimized_vm =
        run_vm(rolang::ir::lower_to_bytecode(optimized));
    require_same_failure(ast, optimized_ir, message, "AST VM versus optimized IR");
    require_same_failure(ast, optimized_vm, message,
                         "AST VM versus optimized IR bytecode VM");
}

void test_source_differential_programs() {
    const std::vector<std::string> programs = {
        "value = 7\nvalue = value + 4\nprint(value, -value, not 0)\n",
        "print(1 + 2, 1.5 + 2.25, 1 + 0.5, 1 / 2)\n"
        "print(-7 // 3, 7 % -3, 2 ** 10, 2 ** -2)\n",
        "def fail():\n"
        "    return 1 // 0\n"
        "print(False and fail(), True or fail())\n"
        "print(0 and fail(), 1 or fail())\n",
        "value = 3\n"
        "if value > 2:\n"
        "    print(\"then\")\n"
        "else:\n"
        "    print(\"else\")\n"
        "count = 3\n"
        "while count > 0:\n"
        "    if count == 2:\n"
        "        print(\"nested\", count)\n"
        "    count = count - 1\n"
        "print(count)\n",
        "value = 10\n"
        "def increment(value):\n"
        "    value = value + 1\n"
        "    return value\n"
        "def read_global():\n"
        "    return value\n"
        "print(increment(2), read_global())\n",
        "__rolang_ir_tmp_0_0 = 91\n"
        "def echo(__rolang_ir_tmp_0_0):\n"
        "    return __rolang_ir_tmp_0_0\n"
        "print(__rolang_ir_tmp_0_0, echo(4))\n",
        "def even(n):\n"
        "    if n == 0:\n"
        "        return True\n"
        "    return odd(n - 1)\n"
        "def odd(n):\n"
        "    if n == 0:\n"
        "        return False\n"
        "    return even(n - 1)\n"
        "def outer(value):\n"
        "    def inner(argument):\n"
        "        return argument + 1\n"
        "    return inner(value)\n"
        "print(even(8), odd(7), outer(40))\n",
        "def mark(value):\n"
        "    print(value)\n"
        "    return value\n"
        "def combine(left, right):\n"
        "    return left * 10 + right\n"
        "print(combine(mark(1), mark(2)))\n",
        "empty = []\n"
        "single = [7]\n"
        "mixed = [1, \"two\", True, None, [3, 4]]\n"
        "numbers = [10, 20, 30]\n"
        "alias = numbers\n"
        "alias[1] = 99\n"
        "append(numbers, 40)\n"
        "nested = [[1], [2, [3]]]\n"
        "nested[1][1][0] = 42\n"
        "print(empty, len(empty), not empty)\n"
        "print(single, len(single), mixed)\n"
        "print(numbers, numbers[1], numbers[3], len(numbers))\n"
        "print(numbers == alias, numbers == [10, 99, 30, 40])\n"
        "print(nested)\n"
        "print(append(empty, \"added\"), empty)\n",
    };

    for (const std::string& source : programs)
        compare_source_paths(source, true);
}

void test_list_runtime_failures_match_all_engines() {
    compare_failure_paths("values = [1]\nprint(values[-1])\n",
                          "negative list index is not supported");
    compare_failure_paths("values = [1]\nprint(values[0.0])\n",
                          "list index must be Int64");
    compare_failure_paths("values = [1]\nvalues[0.0] = 2\n",
                          "list index must be Int64");
    compare_failure_paths("values = [1]\nprint(values[1])\n",
                          "list index out of range");
    compare_failure_paths("values = [1]\nvalues[1] = 2\n",
                          "list index out of range");
    compare_failure_paths("value = 1\nprint(value[0])\n",
                          "indexing requires a list");
    compare_failure_paths("print(len(1))\n", "len() argument must be a list");
    compare_failure_paths("len()\n", "len() takes 1 argument, got 0");
    compare_failure_paths("append(1, 2)\n", "append() first argument must be a list");
    compare_failure_paths("append([], 1, 2)\n",
                          "append() takes 2 arguments, got 3");
    compare_failure_paths("values = []\nappend(values, values)\n",
                          "list mutation would create a reference cycle");
    compare_failure_paths(
        "a = []\n"
        "b = [a]\n"
        "append(a, b)\n",
        "list mutation would create a reference cycle");
    compare_failure_paths(
        "a = []\n"
        "b = [a]\n"
        "b[0] = b\n",
        "list mutation would create a reference cycle");
    compare_failure_paths(
        "a = []\n"
        "alias = a\n"
        "b = [alias]\n"
        "append(a, b)\n",
        "list mutation would create a reference cycle");
    compare_source_paths(
        "a = []\n"
        "inner = [1, 2]\n"
        "outer = [inner]\n"
        "alias = outer\n"
        "append(inner, 3)\n"
        "print(alias == outer, alias[0], len(outer))\n",
        true);
}

Module conditional_phi_module(bool condition) {
    using namespace rolang::ir;
    Module module;
    module.source_name = "conditional_phi.rol";
    module.entry = 0;
    Function function;
    function.id = 0;
    function.name = "<module>";
    function.module_entry = true;
    function.blocks = {
        {0,
         {{Constant{{0, ValueType::Boolean}, condition}, {1, 1}},
          {Constant{{1, ValueType::Int64}, std::int64_t{11}}, {1, 5}},
          {Constant{{2, ValueType::Int64}, std::int64_t{22}}, {1, 9}}},
         Terminator{BranchTruthy{{0, ValueType::Boolean}, 2, 1}, {1, 12}}},
        {1, {}, Terminator{Branch{2}, {2, 1}}},
        {2,
         {{Phi{{3, ValueType::Int64},
               {{0, {1, ValueType::Int64}}, {1, {2, ValueType::Int64}}}},
           {4, 1}},
          {Phi{{4, ValueType::Int64},
               {{0, {2, ValueType::Int64}}, {1, {1, ValueType::Int64}}}},
           {4, 5}},
          {LoadVariable{{5, ValueType::Function}, "print"}, {5, 1}},
          {Call{{6, ValueType::Null}, {5, ValueType::Function},
                {{3, ValueType::Int64}, {4, ValueType::Int64}}},
           {5, 6}}},
         Terminator{Return{Value{6, ValueType::Null}}, {5, 12}}}};
    module.functions.push_back(std::move(function));
    return module;
}

void test_conditional_and_multiple_phi_edges() {
    for (const bool condition : {true, false}) {
        const Module module = conditional_phi_module(condition);
        const auto diagnostics = rolang::ir::verify(module);
        require(diagnostics.empty(), "hand-built multiple-Phi module must verify");
        const Execution interpreted = run_ir(module);
        const Execution generated =
            run_vm(rolang::ir::lower_to_bytecode(module));
        require_same_success(interpreted, generated,
                             "conditional edge-specific Phi lowering");
        require(interpreted.output ==
                    std::vector<std::string>{condition ? "11 22" : "22 11"},
                "conditional Phi should use values from the selected predecessor");
    }
}

Module loop_phi_module() {
    using namespace rolang::ir;
    Module module;
    module.source_name = "loop_phi.rol";
    module.entry = 0;
    Function function;
    function.id = 0;
    function.name = "<module>";
    function.module_entry = true;
    function.blocks = {
        {0,
         {{Constant{{0, ValueType::Int64}, std::int64_t{11}}, {1, 1}},
          {Constant{{1, ValueType::Int64}, std::int64_t{22}}, {1, 5}},
          {Constant{{2, ValueType::Int64}, std::int64_t{1}}, {1, 9}},
          {Constant{{3, ValueType::Int64}, std::int64_t{0}}, {1, 13}}},
         Terminator{Branch{1}, {1, 17}}},
        {1,
         {{Phi{{4, ValueType::Int64},
               {{0, {0, ValueType::Int64}}, {2, {5, ValueType::Int64}}}},
           {2, 1}},
          {Phi{{5, ValueType::Int64},
               {{0, {1, ValueType::Int64}}, {2, {4, ValueType::Int64}}}},
           {2, 5}},
          {Phi{{6, ValueType::Int64},
               {{0, {2, ValueType::Int64}}, {2, {8, ValueType::Int64}}}},
           {2, 9}},
          {BinaryOperation{{7, ValueType::Boolean}, ">", {6, ValueType::Int64},
                           {3, ValueType::Int64}},
           {2, 13}}},
         Terminator{BranchTruthy{{7, ValueType::Boolean}, 2, 3}, {2, 20}}},
        {2,
         {{BinaryOperation{{8, ValueType::Int64}, "-", {6, ValueType::Int64},
                           {2, ValueType::Int64}},
           {3, 1}}},
         Terminator{Branch{1}, {3, 5}}},
        {3,
         {{LoadVariable{{9, ValueType::Function}, "print"}, {4, 1}},
          {Call{{10, ValueType::Null}, {9, ValueType::Function},
                {{4, ValueType::Int64}, {5, ValueType::Int64}}},
           {4, 5}}},
         Terminator{Return{Value{10, ValueType::Null}}, {4, 10}}}};
    module.functions.push_back(std::move(function));
    return module;
}

void test_loop_backedge_parallel_phi_copies() {
    const Module module = loop_phi_module();
    const auto diagnostics = rolang::ir::verify(module);
    require(diagnostics.empty(), "hand-built loop-Phi module must verify");
    const Execution interpreted = run_ir(module);
    const Execution generated = run_vm(rolang::ir::lower_to_bytecode(module));
    require_same_success(interpreted, generated,
                         "loop backedge parallel Phi copies");
    require(interpreted.output == std::vector<std::string>{"22 11"},
            "loop backedge Phi copies should preserve simultaneous SSA values");
}

void test_runtime_failures_and_optimization() {
    compare_failure_paths("print(1 // 0)\n", "division by zero");
    compare_failure_paths("print(9223372036854775807 + 1)\n",
                          "integer overflow");
    compare_failure_paths("print(1e308 * 1e308)\n",
                          "arithmetic result is not finite");
}

Module indirect_call_module() {
    using namespace rolang::ir;
    Module module;
    module.source_name = "indirect_call.rol";
    module.entry = 0;
    Function entry;
    entry.id = 0;
    entry.name = "<module>";
    entry.module_entry = true;
    entry.blocks = {{0,
                     {{MakeFunction{{0, ValueType::Function}, 2}, {1, 1}},
                      {MakeFunction{{1, ValueType::Function}, 1}, {1, 5}},
                      {Call{{2, ValueType::Dynamic}, {1, ValueType::Function},
                            {{0, ValueType::Function}}},
                       {2, 1}},
                      {Call{{3, ValueType::Dynamic}, {2, ValueType::Dynamic}, {}},
                       {2, 10}}},
                     Terminator{Return{Value{3, ValueType::Dynamic}}, {2, 15}}}};

    Function identity;
    identity.id = 1;
    identity.name = "identity";
    identity.parameters = {"value"};
    identity.blocks = {{0,
                        {{LoadVariable{{0, ValueType::Dynamic}, "value"}, {3, 5}}},
                        Terminator{Return{Value{0, ValueType::Dynamic}}, {3, 12}}}};

    Function target;
    target.id = 2;
    target.name = "target";
    target.parameters = {"argument"};
    target.blocks = {{0, {{Constant{{0, ValueType::Null}, std::monostate{}}, {4, 5}}},
                      Terminator{Return{Value{0, ValueType::Null}}, {4, 12}}}};

    module.functions = {std::move(entry), std::move(identity), std::move(target)};
    return module;
}

void test_indirect_function_argument_count_error() {
    const std::string source =
        "def target(argument):\n"
        "    return None\n"
        "def identity(value):\n"
        "    return value\n"
        "function = identity(target)\n"
        "function()\n";
    const rolang::Node tree = rolang::parse(rolang::tokenize(source));
    const Execution ast = run_ast(tree);
    const Module module = indirect_call_module();
    const auto diagnostics = rolang::ir::verify(module);
    require(diagnostics.empty(),
            "indirect function call-count test module should verify");
    const Execution interpreted = run_ir(module);
    const Execution generated = run_vm(rolang::ir::lower_to_bytecode(module));
    require_same_failure(ast, interpreted, "target() takes 1 argument(s), got 0",
                         "AST VM versus indirect IR call");
    require_same_failure(ast, generated, "target() takes 1 argument(s), got 0",
                         "AST VM versus indirect IR bytecode call");
}

void test_execution_and_recursion_limits() {
    const std::string looping = "while True:\n    pass\n";
    const rolang::Node loop_tree =
        rolang::parse(rolang::tokenize(looping));
    const Module loop_module = lower_source(loop_tree);
    const Execution ast_loop = run_ast(loop_tree);
    const Execution ir_loop = run_ir(loop_module);
    const Execution vm_loop =
        run_vm(rolang::ir::lower_to_bytecode(loop_module));
    require_same_failure(ast_loop, ir_loop, "execution limit exceeded",
                         "AST VM versus IR execution limit");
    require_same_failure(ast_loop, vm_loop, "execution limit exceeded",
                         "AST VM versus IR bytecode execution limit");

    const std::string recursive =
        "def recurse(value):\n"
        "    return recurse(value - 1)\n"
        "recurse(1)\n";
    const rolang::Node recursion_tree =
        rolang::parse(rolang::tokenize(recursive));
    const Module recursion_module = lower_source(recursion_tree);
    const Execution ast_recursion = run_ast(recursion_tree);
    const Execution ir_recursion = run_ir(recursion_module);
    const Execution vm_recursion =
        run_vm(rolang::ir::lower_to_bytecode(recursion_module));
    require_same_failure(ast_recursion, ir_recursion, "maximum call depth exceeded",
                         "AST VM versus IR recursion limit");
    require_same_failure(ast_recursion, vm_recursion,
                         "maximum call depth exceeded",
                         "AST VM versus IR bytecode recursion limit");
}

void test_unreachable_trap_and_invalid_ir_rejection() {
    using namespace rolang::ir;
    Module module;
    module.source_name = "unreachable.rol";
    module.entry = 0;
    Function function;
    function.id = 0;
    function.name = "<module>";
    function.module_entry = true;
    function.blocks = {
        {0, {}, Terminator{Branch{1}, {8, 2}}},
        {1, {}, Terminator{Unreachable{}, {9, 3}}}};
    module.functions.push_back(std::move(function));
    require(verify(module).empty(), "reachable Unreachable terminator should verify");

    const Execution interpreted = run_ir(module);
    const Execution generated = run_vm(lower_to_bytecode(module));
    require_same_failure(interpreted, generated, "entered unreachable IR block",
                         "IR interpreter versus bytecode trap");
    require(generated.error.find("9:3") != std::string::npos,
            "bytecode trap should preserve the Unreachable source location");

    module.functions.front().blocks.front().terminator.reset();
    bool rejected_invalid_ir = false;
    try {
        (void)lower_to_bytecode(module);
    } catch (const std::exception& error) {
        require(std::string(error.what()).find("IR verification failed") !=
                    std::string::npos,
                "invalid IR should be rejected with verifier context");
        rejected_invalid_ir = true;
    }
    require(rejected_invalid_ir, "IR bytecode backend accepted invalid IR");

    Module early_return;
    early_return.source_name = "module_return.rol";
    early_return.entry = 0;
    Function entry;
    entry.id = 0;
    entry.name = "<module>";
    entry.module_entry = true;
    entry.blocks = {
        {0,
         {{LoadVariable{{0, ValueType::Function}, "print"}, {10, 1}},
          {Constant{{1, ValueType::Int64}, std::int64_t{42}}, {10, 7}},
          {Call{{2, ValueType::Null}, {0, ValueType::Function},
                {{1, ValueType::Int64}}},
           {10, 1}}},
         Terminator{Return{Value{2, ValueType::Null}}, {10, 15}}},
        {1, {}, Terminator{Unreachable{}, {11, 1}}}};
    early_return.functions.push_back(std::move(entry));
    require(verify(early_return).empty(),
            "module entry return with a trailing unreachable block should verify");
    const Execution return_ir = run_ir(early_return);
    const Execution return_vm =
        run_vm(lower_to_bytecode(early_return));
    require_same_success(return_ir, return_vm,
                         "module-entry early return with trailing bytecode");
    require(return_vm.output == std::vector<std::string>{"42"},
            "module-entry return should work when later blocks follow it");
}

void test_entry_phi_without_predecessor_preserves_error_and_effects() {
    using namespace rolang::ir;
    Module module;
    module.source_name = "entry_phi.rol";
    module.entry = 0;
    Function entry;
    entry.id = 0;
    entry.name = "<module>";
    entry.module_entry = true;
    entry.blocks = {
        {0,
         {{LoadVariable{{0, ValueType::Function}, "print"}, {1, 1}},
          {Constant{{1, ValueType::String}, std::string{"before"}}, {1, 7}},
          {Call{{2, ValueType::Null}, {0, ValueType::Function},
                {{1, ValueType::String}}},
           {1, 1}},
          {Constant{{3, ValueType::Boolean}, false}, {2, 1}},
          {Phi{{4, ValueType::Boolean}, {{0, {4, ValueType::Boolean}}}},
           {2, 5}}},
         Terminator{BranchTruthy{{3, ValueType::Boolean}, 0, 1}, {2, 10}}},
        {1, {}, Terminator{Return{}, {3, 1}}}};
    module.functions.push_back(std::move(entry));
    require(verify(module).empty(),
            "entry-block loop Phi should pass structural verification");

    const Execution interpreted = run_ir(module);
    const Execution generated = run_vm(lower_to_bytecode(module));
    require_same_failure(interpreted, generated,
                         "phi instruction has no predecessor block",
                         "entry Phi without a predecessor");
    require(generated.output == std::vector<std::string>{"before"},
            "instructions before an entry Phi should execute before its error");
    require(generated.error.find("2:5") != std::string::npos,
            "entry Phi error should preserve the Phi source location");
}

void test_shared_ir_preparation_pipeline() {
    const std::string source = "value = 1 + 2\nprint(value)\n";
    const auto unoptimized = rolang::ir::prepare_source(
        source, "pipeline.rol");
    const auto optimized = rolang::ir::prepare_source(
        source, "pipeline.rol", true);
    require(unoptimized.success() && optimized.success(),
            "shared pipeline should prepare valid source with or without optimization");
    require(rolang::ir::verify(*unoptimized.module).empty() &&
                rolang::ir::verify(*optimized.module).empty(),
            "shared pipeline results should both be verifier-valid");

    rolang::ir::Module invalid;
    invalid.source_name = "invalid_pipeline.rol";
    invalid.entry = 0;
    rolang::ir::Function entry;
    entry.id = 0;
    entry.name = "<module>";
    entry.module_entry = true;
    entry.blocks = {{0, {}, std::nullopt}};
    rolang::ir::Function empty_function;
    empty_function.id = 1;
    empty_function.name = "empty";
    invalid.functions.push_back(std::move(entry));
    invalid.functions.push_back(std::move(empty_function));

    const auto expected_diagnostics = rolang::ir::verify(invalid);
    const auto rejected = rolang::ir::prepare_module(invalid);
    require(!rejected.success() &&
                rejected.diagnostics.size() == expected_diagnostics.size() &&
                rejected.diagnostics.size() > 1,
            "shared module preparation should preserve all verifier diagnostics");
    for (std::size_t index = 0; index < expected_diagnostics.size(); ++index)
        require(rejected.diagnostics[index] ==
                    rolang::ir::format_diagnostic(expected_diagnostics[index]),
                "shared module preparation should keep verifier diagnostic order");

    const auto rejected_before_opt =
        rolang::ir::prepare_module(invalid, true);
    require(!rejected_before_opt.success() &&
                rejected_before_opt.diagnostics.size() == 1 &&
                rejected_before_opt.diagnostics.front().find(
                    "IR verification failed before optimization") !=
                    std::string::npos,
            "optimized preparation must reject invalid input before running passes");

    const auto invalid_source = rolang::ir::prepare_source(
        "print(missing)\n", "pipeline.rol");
    require(!invalid_source.success() &&
                invalid_source.diagnostics.size() == 1 &&
                invalid_source.diagnostics.front().find(
                    "pipeline.rol:1:7: semantic error[undefined-name]") == 0,
            "shared source preparation should return semantic diagnostics with locations");
}

} // namespace

int main() {
    try {
        test_source_differential_programs();
        test_list_runtime_failures_match_all_engines();
        test_conditional_and_multiple_phi_edges();
        test_loop_backedge_parallel_phi_copies();
        test_runtime_failures_and_optimization();
        test_indirect_function_argument_count_error();
        test_execution_and_recursion_limits();
        test_unreachable_trap_and_invalid_ir_rejection();
        test_entry_phi_without_predecessor_preserves_error_and_effects();
        test_shared_ir_preparation_pipeline();
    } catch (const std::exception& error) {
        std::cerr << "IR bytecode backend test failure: " << error.what() << '\n';
        return 1;
    }
    std::cout << "IR bytecode backend tests passed\n";
    return 0;
}
