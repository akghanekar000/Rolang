#include "ir/ir.hpp"
#include "ir/ir_interpreter.hpp"
#include "ir/ir_verifier.hpp"
#include "semantic/semantic_analyzer.hpp"

#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

std::vector<std::string> run_ir(
    const std::string& source, rolang::ir::InterpreterOptions options = {}) {
    const rolang::Node tree = rolang::parse(rolang::tokenize(source));
    rolang::semantics::AnalysisOptions analysis_options;
    analysis_options.source_name = "ir_interpreter_test.rol";
    const auto analysis =
        rolang::semantics::SemanticAnalyzer{}.analyze(tree, analysis_options);
    if (analysis.has_errors())
        throw std::runtime_error("test source failed semantic analysis");
    const auto module = rolang::ir::lower(tree, analysis, analysis_options.source_name);
    const auto diagnostics = rolang::ir::verify(module);
    if (!diagnostics.empty())
        throw std::runtime_error("test IR failed verification: " +
                                 rolang::ir::format_diagnostic(diagnostics.front()));
    options.show_output = false;
    rolang::ir::Interpreter interpreter(options);
    interpreter.run(module);
    return interpreter.output();
}

void require_runtime_error(
    const std::string& source, const std::string& expected,
    rolang::ir::InterpreterOptions options = {}) {
    try {
        (void)run_ir(source, options);
    } catch (const std::exception& error) {
        const std::string message = error.what();
        require(message.find(expected) != std::string::npos,
                "expected runtime error containing '" + expected + "', got '" + message + "'");
        require(message.find("function @") != std::string::npos,
                "runtime error should identify its function");
        require(message.find("bb") != std::string::npos,
                "runtime error should identify its basic block");
        return;
    }
    throw std::runtime_error("expected IR runtime error containing '" + expected + "'");
}

void test_integer_and_float_arithmetic() {
    const auto output = run_ir(
        "print(9223372036854775807)\n"
        "print(1 + 2, 1.5 + 2.25, 1 + 0.5, 1 / 2)\n"
        "print(-7 // 3, 7 // -3, -7 % 3, 7 % -3)\n"
        "print(-5.5 % 2.0, 5.5 % -2.0)\n");
    require(output == std::vector<std::string>{
        "9223372036854775807", "3 3.75 1.5 0.5", "-3 -3 2 -2", "-1.5 1.5"},
        "IR interpreter arithmetic differed from Rolang numeric semantics");
}

void test_boolean_equality_mixed_comparisons_strings_and_null() {
    const auto output = run_ir(
        "print(1 == 1, 1 == 1.0, True == 1, True == True, None == None)\n"
        "print(9007199254740993 > 9007199254740992.0)\n"
        "print(-9007199254740993 < -9007199254740992.0)\n"
        "print(True and not False, False or True)\n"
        "print(\"rol\" + \"ang\", None)\n"
        "def same():\n"
        "    return None\n"
        "def other():\n"
        "    return None\n"
        "print(same == same, same == other)\n");
    require(output == std::vector<std::string>{
        "True False False True True", "True", "True", "True True", "rolang None",
        "True False"},
        "IR interpreter values or comparison behavior was incorrect");
}

void test_assignments_functions_recursion_returns_and_control_flow() {
    const auto output = run_ir(
        "value = 10\n"
        "def factorial(n):\n"
        "    if n <= 1:\n"
        "        return 1\n"
        "    return n * factorial(n - 1)\n"
        "def local(value):\n"
        "    value = value + 1\n"
        "    return value\n"
        "print(factorial(5), local(2), value)\n"
        "count = 3\n"
        "while count > 0:\n"
        "    if count == 2:\n"
        "        print(\"two\")\n"
        "    count = count - 1\n"
        "print(count)\n");
    require(output == std::vector<std::string>{"120 3 10", "two", "0"},
            "IR function frames, returns, or control flow were incorrect");
}

void test_short_circuit_boolean_execution() {
    const auto output = run_ir(
        "def fail():\n"
        "    return 1 // 0\n"
        "print(False and fail())\n"
        "print(True or fail())\n"
        "print(True and 5, False or 0)\n");
    require(output == std::vector<std::string>{"False", "True", "True False"},
            "IR short-circuit branches did not skip unselected calls or return Booleans");
}

void test_runtime_errors_and_context() {
    require_runtime_error("print(1 / 0)\n", "division by zero");
    require_runtime_error("print(1 / -0.0)\n", "division by zero");
    require_runtime_error("print(9223372036854775807 + 1)\n", "integer overflow");
    require_runtime_error("print(-(-9223372036854775808))\n", "integer overflow");
    require_runtime_error("print(1e308 * 1e308)\n", "arithmetic result is not finite");
    require_runtime_error(
        "def add(value):\n"
        "    return value + 1\n"
        "print(add(True))\n",
        "numeric operation requires numbers");
    require_runtime_error(
        "def less(value):\n"
        "    return value < 1\n"
        "print(less(True))\n",
        "numeric operation requires numbers");
}

void test_execution_and_recursion_limits() {
    rolang::ir::InterpreterOptions bounded;
    bounded.instruction_limit = 12;
    require_runtime_error("while True:\n    pass\n", "execution limit exceeded", bounded);

    rolang::ir::InterpreterOptions shallow;
    shallow.recursion_limit = 3;
    require_runtime_error(
        "def recurse(n):\n"
        "    if n == 0:\n"
        "        return 0\n"
        "    return recurse(n - 1)\n"
        "recurse(10)\n",
        "maximum call depth exceeded", shallow);
}

void test_interpreter_rejects_unverified_ir() {
    const rolang::Node tree = rolang::parse(rolang::tokenize("pass\n"));
    const auto analysis = rolang::semantics::SemanticAnalyzer{}.analyze(tree);
    auto module = rolang::ir::lower(tree, analysis);
    module.functions.at(module.entry).blocks.front().terminator.reset();

    try {
        rolang::ir::Interpreter interpreter({100, 10, false});
        interpreter.run(module);
    } catch (const std::exception& error) {
        require(std::string(error.what()).find("IR verification failed") != std::string::npos,
                "interpreter must reject malformed IR before execution");
        return;
    }
    throw std::runtime_error("interpreter executed unverified IR");
}

} // namespace

int main() {
    try {
        test_integer_and_float_arithmetic();
        test_boolean_equality_mixed_comparisons_strings_and_null();
        test_assignments_functions_recursion_returns_and_control_flow();
        test_short_circuit_boolean_execution();
        test_runtime_errors_and_context();
        test_execution_and_recursion_limits();
        test_interpreter_rejects_unverified_ir();
    } catch (const std::exception& error) {
        std::cerr << "IR interpreter test failure: " << error.what() << '\n';
        return 1;
    }
    std::cout << "IR interpreter tests passed\n";
    return 0;
}
