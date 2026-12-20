#include "backend.hpp"

#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

std::vector<std::string> run(const std::string& source) {
    const rolang::Node tree = rolang::parse(rolang::tokenize(source));
    const rolang::Code code = rolang::compile(tree);
    rolang::VM vm(false);
    vm.run(code);
    return vm.output();
}

void require_error(const std::string& source, const std::string& expected) {
    try {
        (void)run(source);
    } catch (const std::exception& error) {
        require(std::string(error.what()).find(expected) != std::string::npos,
                "expected error containing '" + expected + "', got '" + error.what() + "'");
        return;
    }
    throw std::runtime_error("expected runtime error containing '" + expected + "'");
}

void test_compiled_literal_tags() {
    const auto code = rolang::compile(rolang::parse(rolang::tokenize(
        "print(4)\nprint(4.0)\nprint(4e0)\n")));
    std::vector<rolang::ValueType> types;
    for (const auto& instruction : code.instructions) {
        if (instruction.op == rolang::Op::Constant &&
            (instruction.value.type() == rolang::ValueType::Int64 ||
             instruction.value.type() == rolang::ValueType::Float64))
            types.push_back(instruction.value.type());
    }
    require(types.size() == 3, "expected three numeric bytecode constants");
    require(types[0] == rolang::ValueType::Int64, "integer spelling must compile as Int64");
    require(types[1] == rolang::ValueType::Float64, "decimal spelling must compile as Float64");
    require(types[2] == rolang::ValueType::Float64, "exponent spelling must compile as Float64");
}

void test_numeric_runtime_operations() {
    const auto output = run(
        "print(9223372036854775807)\n"
        "print(-9223372036854775808)\n"
        "print(1 + 2)\n"
        "print(1.5 + 2.25)\n"
        "print(1 + 0.5)\n"
        "print(9007199254740993 + 0, 9007199254740993 + 0.0)\n"
        "print(-7 // 3)\n"
        "print(-7 % 3)\n"
        "print(2 ** 10)\n"
        "print(2 ** -2)\n"
        "print(1 / 2)\n");
    require(output == std::vector<std::string>{
        "9223372036854775807", "-9223372036854775808", "3", "3.75", "1.5",
        "9007199254740993 9.007199254740992e+15", "-3", "2", "1024", "0.25", "0.5"},
        "numeric operations returned unexpected values");
}

void test_comparisons_booleans_strings_null_and_calls() {
    const auto output = run(
        "def add(a, b):\n"
        "    return a + b\n"
        "print(1 < 2, 1 == 1, 1 == 1.0, True == 1, True == False)\n"
        "print(True and not False, False or True)\n"
        "print(9007199254740993 == 9007199254740992.0)\n"
        "print(\"rol\" + \"ang\")\n"
        "print(None, not None, None == None)\n"
        "print(add(19, 23))\n"
        "def same():\n"
        "    return None\n"
        "def other():\n"
        "    return None\n"
        "print(same == same, same == other)\n"
        "def empty():\n"
        "    return\n"
        "print(empty())\n");
    require(output == std::vector<std::string>{
        "True True False False False", "True True", "False", "rolang", "None True True",
        "42", "True False", "None"},
        "runtime value behavior or function return value was incorrect");
}

void test_exact_mixed_numeric_comparisons() {
    const auto output = run(
        "print(9007199254740993 == 9007199254740992.0)\n"
        "print(9007199254740993 > 9007199254740992.0)\n"
        "print(-9007199254740993 < -9007199254740992.0)\n"
        "print(9223372036854775807 < 9223372036854775808.0)\n"
        "print(9223372036854775807 == 9223372036854775807.0)\n"
        "print(9223372036854775807 > 9223372036854774784.0)\n"
        "print(-9223372036854775808 == -9223372036854775808.0)\n"
        "print(-9223372036854775808 > -9223372036854777856.0)\n"
        "print(1 < 1.5, 2 > 1.5, -1 > -1.5)\n"
        "print(0 == -0.0, 0 <= -0.0, 0 >= -0.0)\n"
        "print(9007199254740993 >= 9007199254740992.0, 9007199254740992 <= 9007199254740992.0)\n"
        "print(-9223372036854775808 / -1 == 9223372036854775808.0)\n");
    require(output == std::vector<std::string>{
        "False", "True", "True", "True", "False", "True", "False", "True",
        "True True True", "False True True", "True True", "True"},
        "mixed Int64/Float64 comparison lost precision or mishandled boundaries");
}

void test_boolean_numeric_rejection() {
    for (const std::string expression : {
             "True + 1", "False - 1", "True * 2", "True / 2", "True // 2",
             "True % 2", "True ** 2", "-True", "+False", "True < 1",
             "False >= False"}) {
        require_error("print(" + expression + ")\n", "numeric operation requires numbers");
    }

    const auto output = run("print(True == True, False == False, True == False)\n"
                            "print(True == 1, False == 0, 1 == 1.0)\n");
    require(output == std::vector<std::string>{"True True False", "False False False"},
            "Boolean or cross-type equality did not require matching types");
}

void test_float_edges_and_non_finite_values() {
    const auto output = run(
        "print(-1.25, 1.25)\n"
        "print(5e-324 > 0.0, 1e308 < 1.7e308)\n"
        "print(-0.0, -0.0 == 0.0, not -0.0)\n"
        "print(-5.5 % 2.0, 5.5 % -2.0)\n"
        "print(-7.5 // 2.0, 7.5 // -2.0)\n"
        "print(0.1, 1.2345678901234567, 5e-324)\n"
        "print(1.7976931348623157e308)\n");
    require(output == std::vector<std::string>{
        "-1.25 1.25", "True True", "-0 True True", "-1.5 1.5", "-4 -4",
        "0.1 1.2345678901234567 5e-324", "1.7976931348623157e+308"},
        "Float64 edge behavior did not match the documented policy");

    for (double non_finite : {
             std::numeric_limits<double>::infinity(),
             -std::numeric_limits<double>::infinity(),
             std::numeric_limits<double>::quiet_NaN()}) {
        bool rejected = false;
        try {
            (void)rolang::Value::float64(non_finite);
        } catch (const std::runtime_error&) {
            rejected = true;
        }
        require(rejected, "non-finite Float64 value entered the runtime");
    }
}

void test_checked_errors() {
    require_error("print(9223372036854775807 + 1)\n", "integer overflow");
    require_error("print(-9223372036854775808 - 1)\n", "integer overflow");
    require_error("print(-9223372036854775808 + -1)\n", "integer overflow");
    require_error("print(9223372036854775807 - -1)\n", "integer overflow");
    require_error("print(-9223372036854775808 * -1)\n", "integer overflow");
    require_error("print(-9223372036854775808 * 2)\n", "integer overflow");
    require_error("print(-(-9223372036854775808))\n", "integer overflow");
    require_error("print(3037000500 * 3037000500)\n", "integer overflow");
    require_error("print(2 ** 63)\n", "integer overflow");
    require_error("print(1 // 0)\n", "division by zero");
    require_error("print(1 % 0)\n", "modulo by zero");
    require_error("print(1.0 / 0.0)\n", "division by zero");
    require_error("print(1 / -0.0)\n", "division by zero");
    require_error("print(-9223372036854775808 // -1)\n", "integer overflow");
    require_error("print(9223372036854775808)\n", "integer literal out of range");
    require_error("print(1e308 * 1e308)\n", "arithmetic result is not finite");
    require_error("print(0 ** -1)\n", "arithmetic result is not finite");
    require_error("print((-1.0) ** 0.5)\n", "arithmetic result is not finite");

    const auto boundary_results = run(
        "print(-9223372036854775808 % -1)\n"
        "print(-7 // 3, 7 // -3, -7 // -3)\n"
        "print(-7 % 3, 7 % -3, -7 % -3)\n"
        "print(2 ** -1, 1 ** -20)\n");
    require(boundary_results == std::vector<std::string>{
        "0", "-3 -3 2", "2 -2 -1", "0.5 1"},
        "integer division, modulo, or negative exponent boundary behavior was incorrect");
}

void require_cycle_rejection_without_mutation(const std::string& operation) {
    const rolang::Value a =
        rolang::Value::list(std::vector<rolang::Value>{});
    const rolang::Value alias = a;
    const rolang::Value b = rolang::Value::list({alias});
    bool rejected = false;
    try {
        if (operation == "append a") {
            (void)rolang::ValueOperations::list_append(a, a);
        } else if (operation == "append b to a") {
            (void)rolang::ValueOperations::list_append(a, b);
        } else if (operation == "set b[0] to b") {
            rolang::ValueOperations::list_set(
                b, rolang::Value::int64(0), b);
        } else if (operation == "append b to aliased a") {
            (void)rolang::ValueOperations::list_append(alias, b);
        } else {
            throw std::runtime_error("unknown cycle mutation test");
        }
    } catch (const std::runtime_error& error) {
        rejected = std::string(error.what()).find(
                       "list mutation would create a reference cycle") !=
                   std::string::npos;
    }

    require(rejected, operation + " should reject the cycle-producing mutation");
    require(*rolang::ValueOperations::list_length(a).get_int64() == 0,
            operation + " changed the empty list before rejecting the cycle");
    require(*rolang::ValueOperations::list_length(b).get_int64() == 1,
            operation + " changed the existing nested list before rejecting the cycle");
    require(rolang::ValueOperations::equal(
                rolang::ValueOperations::list_get(b, rolang::Value::int64(0)), a),
            operation + " corrupted the existing nested element");
    require(rolang::ValueOperations::equal(a, alias),
            operation + " broke the existing alias");
    require(rolang::ValueOperations::display(a) == "[]" &&
                rolang::ValueOperations::display(b) == "[[]]",
            operation + " left a corrupted list representation");
}

void test_list_cycle_rejection_preserves_existing_values() {
    require_cycle_rejection_without_mutation("append a");
    require_cycle_rejection_without_mutation("append b to a");
    require_cycle_rejection_without_mutation("set b[0] to b");
    require_cycle_rejection_without_mutation("append b to aliased a");

    const rolang::Value inner = rolang::Value::list({rolang::Value::int64(7)});
    const rolang::Value outer = rolang::Value::list({inner});
    const rolang::Value alias = outer;
    (void)rolang::ValueOperations::list_append(inner, rolang::Value::int64(8));
    require(rolang::ValueOperations::equal(alias, outer),
            "valid shared aliases should retain list identity");
    require(rolang::ValueOperations::display(outer) == "[[7, 8]]",
            "valid non-cyclic nested list mutation should succeed");
}

} // namespace

int main() {
    try {
        test_compiled_literal_tags();
        test_numeric_runtime_operations();
        test_comparisons_booleans_strings_null_and_calls();
        test_exact_mixed_numeric_comparisons();
        test_boolean_numeric_rejection();
        test_float_edges_and_non_finite_values();
        test_checked_errors();
        test_list_cycle_rejection_preserves_existing_values();
    } catch (const std::exception& error) {
        std::cerr << "runtime test failure: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
