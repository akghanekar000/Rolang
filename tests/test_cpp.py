import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


COMPILER = Path(sys.argv.pop(1)).resolve()


class CppCompilerTests(unittest.TestCase):
    def run_source(self, source, command="run", *options):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "program.rol"
            path.write_text(source, encoding="utf-8")
            return subprocess.run(
                [str(COMPILER), command, str(path), *options],
                text=True,
                capture_output=True,
                check=False,
            )

    def assert_runs(self, source, expected):
        result = self.run_source(source)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.splitlines(), expected)

    def assert_fails(self, source, message, command="run"):
        result = self.run_source(source, command)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(message, result.stderr)

    def assert_native_differential(self, source, error=None, location=None):
        engines = {
            "run": self.run_source(source, "run"),
            "run-ir": self.run_source(source, "run-ir"),
            "run-ir-vm": self.run_source(source, "run-ir-vm"),
        }
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "program.rol"
            path.write_text(source, encoding="utf-8")
            for name, options in (
                ("build-native", []),
                ("build-native --opt", ["--opt"]),
            ):
                executable = Path(directory) / (
                    "program-opt" if options else "program"
                )
                built = subprocess.run(
                    [
                        str(COMPILER),
                        "build-native",
                        str(path),
                        "-o",
                        str(executable),
                        *options,
                    ],
                    text=True,
                    capture_output=True,
                    check=False,
                    timeout=30,
                )
                self.assertEqual(built.returncode, 0, built.stderr)
                engines[name] = subprocess.run(
                    [str(executable)],
                    text=True,
                    capture_output=True,
                    check=False,
                    timeout=15,
                )

        if error is None:
            for name, result in engines.items():
                with self.subTest(engine=name):
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(result.stderr, "")
                    self.assertEqual(result.stdout, engines["run"].stdout)
            return

        expected_output = engines["run"].stdout
        for name, result in engines.items():
            with self.subTest(engine=name):
                self.assertNotEqual(result.returncode, 0, result.stdout)
                self.assertIn(error, result.stderr)
                self.assertEqual(result.stdout, expected_output)
                if location is not None:
                    if isinstance(location, int):
                        self.assertRegex(
                            result.stderr,
                            rf"(?:line {location}:\d+|\({location}:\d+\))",
                        )
                        continue
                    locations = (
                        location
                        if isinstance(location[0], tuple)
                        else (location,)
                    )
                    self.assertTrue(
                        any(
                            re.search(
                                rf"(?<!\d){line}[:(]{column}(?!\d)",
                                result.stderr,
                            )
                            for line, column in locations
                        ),
                        f"expected one of {locations}, got: {result.stderr}",
                    )

    def test_calls_nested_calls_recursion_and_argument_order(self):
        self.assert_runs(
            """\
def combine(a, b):
    return a * 10 + b
def factorial(n):
    if n <= 1:
        return 1
    return n * factorial(n - 1)
print(combine(combine(1, 2), combine(3, 4)))
print(factorial(5))
""",
            ["154", "120"],
        )

    def test_multiline_call_and_trailing_commas(self):
        self.assert_runs(
            """\
def add(a, b,):
    return a + b
print(
    add(2, 3,),
)
""",
            ["5"],
        )

    def test_function_frames_keep_locals_separate_from_globals(self):
        self.assert_runs(
            """\
value = 10
def increment(value):
    value = value + 1
    return value
print(increment(2))
print(value)
""",
            ["3", "10"],
        )

    def test_calls_inside_branches_and_loops_keep_jump_targets_valid(self):
        self.assert_runs(
            """\
def positive(value):
    return value > 0
def identity(value):
    return value
count = 2
while positive(identity(count)):
    if positive(identity(count - 1)):
        print(count)
    count = count - 1
""",
            ["2"],
        )

    def test_normal_deep_and_infinite_recursion(self):
        self.assert_runs(
            """\
def recurse(n):
    if n == 0:
        return 0
    return recurse(n - 1)
print(recurse(20))
""",
            ["0"],
        )
        self.assert_fails(
            "def recurse(n):\n    return recurse(n - 1)\nrecurse(500)\n",
            "maximum call depth exceeded",
        )
        self.assert_fails(
            "def recurse():\n    return recurse()\nrecurse()\n",
            "maximum call depth exceeded",
        )

    def test_instruction_limit_still_stops_non_recursive_loops(self):
        self.assert_fails("while True:\n    pass\n", "execution limit exceeded")

    def test_short_circuit_skips_unselected_operand(self):
        self.assert_runs(
            """\
print(False and missing_name)
print(True or missing_name)
print(0 and missing_name)
print(1 or missing_name)
""",
            ["False", "True", "False", "True"],
        )

    def test_and_or_short_circuit_and_return_booleans(self):
        self.assert_runs(
            """\
print(0 and missing_name)
print(1 or missing_name)
print("left" and "right")
print("" or "fallback")
""",
            ["False", "True", "True", "True"],
        )

    def test_mixed_boolean_and_comparison_precedence(self):
        self.assert_runs(
            """\
print(not 1 == 2 and 3 < 4 or False)
print(not (1 < 2) or 3 == 3 and False)
""",
            ["True", "False"],
        )

    def test_print_marker_collision_and_function_shadowing(self):
        self.assert_runs(
            """\
print("__rolang_builtin_print__")
def print(value):
    return value + 1
print(print(4))
""",
            ["__rolang_builtin_print__"],
        )
        self.assert_fails(
            'ordinary = "__rolang_builtin_print__"\nordinary()\n',
            "object is not callable",
        )

    def test_return_is_only_valid_inside_functions(self):
        self.assert_fails("return 1\n", "return outside a function", "check")
        self.assert_fails("if True:\n    return 1\n", "return outside a function", "check")
        self.assert_runs(
            """\
def choose():
    if True:
        return 7
    return 0
print(choose())
""",
            ["7"],
        )

    def test_check_reports_semantic_errors_with_source_locations(self):
        result = self.run_source("print(missing)\n", "check")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout, "")
        self.assertRegex(
            result.stderr,
            r"program\.rol:1:7: semantic error\[undefined-name\]: undefined name 'missing'",
        )

        result = self.run_source(
            "def add(a, b):\n    return a + b\nadd(1)\n",
            "check",
        )
        self.assertEqual(result.returncode, 1)
        self.assertRegex(
            result.stderr,
            r"program\.rol:3:1: semantic error\[argument-count\]: "
            r"function 'add' expects 2 arguments, got 1",
        )
        self.assertRegex(result.stderr, r"program\.rol:1:1: note: function declared here")

    def test_ir_command_lowers_source_into_typed_functions_and_control_flow(self):
        source = """\
def add(left, right):
    if left < right:
        return left + right
    return left - right
value = add(2, 3)
while value > 0:
    value = value - 1
print(value)
"""
        result = self.run_source(source, "ir")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("function @<module>#0()", result.stdout)
        self.assertIn("function @add#1(%left:dynamic, %right:dynamic)", result.stdout)
        self.assertIn("const i64 2", result.stdout)
        self.assertIn("binary '<'", result.stdout)
        self.assertIn("make_function @add#1", result.stdout)
        self.assertIn("br.truthy", result.stdout)
        self.assertIn(" = call ", result.stdout)
        self.assertIn("ret ", result.stdout)

    def test_ir_command_reports_semantic_errors(self):
        self.assert_fails("print(True + 1)\n", "semantic error[invalid-operator]", "ir")

    def test_ir_opt_flag_prints_optimized_instructions(self):
        source = "value = (10 + 20) * 2\nprint(value)\n"
        unoptimized = self.run_source(source, "ir")
        optimized = self.run_source(source, "ir", "--opt")
        self.assertEqual(unoptimized.returncode, 0, unoptimized.stderr)
        self.assertEqual(optimized.returncode, 0, optimized.stderr)
        self.assertIn("binary '+'", unoptimized.stdout)
        self.assertIn("binary '*'", unoptimized.stdout)
        self.assertIn("const i64 60", optimized.stdout)
        self.assertNotIn("binary '+'", optimized.stdout)
        self.assertNotIn("binary '*'", optimized.stdout)

    def test_ir_and_run_ir_opt_simplify_constant_control_flow(self):
        source = """\
if True:
    print("kept")
else:
    print("removed")
"""
        optimized_ir = self.run_source(source, "ir", "--opt")
        unoptimized = self.run_source(source, "run-ir")
        optimized_run = self.run_source(source, "run-ir", "--opt")

        self.assertEqual(optimized_ir.returncode, 0, optimized_ir.stderr)
        self.assertNotIn("br.truthy", optimized_ir.stdout)
        self.assertNotIn('"removed"', optimized_ir.stdout)
        self.assertIn('"kept"', optimized_ir.stdout)
        self.assertEqual(unoptimized.returncode, 0, unoptimized.stderr)
        self.assertEqual(optimized_run.returncode, 0, optimized_run.stderr)
        self.assertEqual(optimized_run.stdout, unoptimized.stdout)
        self.assertEqual(optimized_run.stdout.splitlines(), ["kept"])

    def test_run_ir_executes_the_hello_program_and_matches_vm_output(self):
        bytecode = subprocess.run(
            [str(COMPILER), "run", "examples/hello.rol"],
            text=True,
            capture_output=True,
            check=False,
        )
        interpreted = subprocess.run(
            [str(COMPILER), "run-ir", "examples/hello.rol"],
            text=True,
            capture_output=True,
            check=False,
        )
        self.assertEqual(bytecode.returncode, 0, bytecode.stderr)
        self.assertEqual(interpreted.returncode, 0, interpreted.stderr)
        self.assertEqual(interpreted.stdout, bytecode.stdout)
        self.assertEqual(
            interpreted.stdout.splitlines(),
            [
                "Hello from Rolang",
                "factorial(5) = 120",
                "3",
                "2",
                "1",
            ],
        )

    def test_run_ir_vm_executes_verified_ir_bytecode(self):
        source = """\
def factorial(n):
    if n <= 1:
        return 1
    return n * factorial(n - 1)
print(factorial(6))
value = 3
while value > 0:
    print(value)
    value = value - 1
"""
        bytecode = self.run_source(source, "run")
        generated = self.run_source(source, "run-ir-vm")
        optimized = self.run_source(source, "run-ir-vm", "--opt")
        self.assertEqual(bytecode.returncode, 0, bytecode.stderr)
        self.assertEqual(generated.returncode, 0, generated.stderr)
        self.assertEqual(optimized.returncode, 0, optimized.stderr)
        self.assertEqual(generated.stdout, bytecode.stdout)
        self.assertEqual(optimized.stdout, bytecode.stdout)

    def test_lists_match_vm_and_ir_engines_with_and_without_optimization(self):
        source = """\
empty = []
single = [7]
mixed = [1, "two", True, None, [3, 4]]
numbers = [10, 20, 30]
alias = numbers
alias[1] = 99
append(numbers, 40)
nested = [[1], [2, [3]]]
nested[1][1][0] = 42
print(empty, len(empty), not empty)
print(single, len(single), not single, mixed)
print(numbers, numbers[1], numbers[3], len(numbers))
print(numbers == alias, numbers == [10, 99, 30, 40])
print(nested)
print(append(empty, "added"), empty)
"""
        expected = [
            "[] 0 True",
            '[7] 1 False [1, "two", True, None, [3, 4]]',
            "[10, 99, 30, 40] 99 40 4",
            "True False",
            "[[1], [2, [42]]]",
            'None ["added"]',
        ]
        checked = self.run_source(source, "check")
        self.assertEqual(checked.returncode, 0, checked.stderr)
        for command, options in (
            ("run", []),
            ("run-ir", []),
            ("run-ir", ["--opt"]),
            ("run-ir-vm", []),
            ("run-ir-vm", ["--opt"]),
        ):
            with self.subTest(engine=command, options=options):
                result = self.run_source(source, command, *options)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout.splitlines(), expected)

    def test_list_runtime_errors_are_source_located_across_engines(self):
        cases = (
            ("values = [1]\nprint(values[-1])\n", "negative list index is not supported", 2),
            ("values = [1]\nprint(values[0.0])\n", "list index must be Int64", 2),
            ("values = [1]\nvalues[0.0] = 2\n", "list index must be Int64", 2),
            ("values = [1]\nprint(values[1])\n", "list index out of range", 2),
            ("print(len(1))\n", "len() argument must be a list", 1),
            ("len()\n", "len() takes 1 argument, got 0", 1),
            ("append(1, 2)\n", "append() first argument must be a list", 1),
            ("append([], 1, 2)\n", "append() takes 2 arguments, got 3", 1),
            ("print(missing[0])\n", "undefined name 'missing'", 1),
        )
        for source, message, line in cases:
            for command, options in (
                ("run", []),
                ("run-ir", []),
                ("run-ir", ["--opt"]),
                ("run-ir-vm", []),
                ("run-ir-vm", ["--opt"]),
            ):
                with self.subTest(command=command, options=options, message=message):
                    result = self.run_source(source, command, *options)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn(message, result.stderr)
                    self.assertRegex(result.stderr, rf"(?<!\d){line}[:(]")

    def test_native_differential_lists_and_aliasing(self):
        self.assert_native_differential(
            """\
def identity(value):
    return value
empty = []
numbers = [10, 20, 30]
alias = numbers
nested = [empty, [True, "mixed", None, numbers]]
numbers[1] = 99
append(alias, 40)
returned = identity(numbers)
print(empty, len(empty), not empty, not numbers)
print(numbers, numbers[1], len(numbers), numbers == alias, numbers == [10, 99, 30, 40])
print(nested, nested[1][3] == returned)
print(returned == numbers, append(empty, 7), empty)
"""
        )

    def test_native_differential_builtin_shadowing(self):
        self.assert_native_differential(
            """\
def len(values):
    return values[0]
def append(left, right):
    return left + right
print(len([17]), append(20, 22))
"""
        )
        self.assert_native_differential(
            """\
def count(values):
    return 12
def append_value(values, item):
    append(values, item)
    return 34
def call_shadowed(len, append, values):
    append(values, 5)
    return len(values)
items = []
print(call_shadowed(count, append_value, items), items)
"""
        )

    def test_native_differential_list_runtime_errors_and_cycles(self):
        cases = (
            ("values = [1]\nprint(values[-1])\n", "negative list index is not supported", 2),
            ("values = [1]\nprint(values[0.0])\n", "list index must be Int64", 2),
            ("values = [1]\nvalues[0.0] = 2\n", "list index must be Int64", 2),
            ("values = [1]\nprint(values[1])\n", "list index out of range", 2),
            ("values = [1]\nvalues[1] = 2\n", "list index out of range", 2),
            ("print(len(1))\n", "len() argument must be a list", 1),
            ("len()\n", "len() takes 1 argument, got 0", 1),
            ("append(1, 2)\n", "append() first argument must be a list", 1),
            ("append([], 1, 2)\n", "append() takes 2 arguments, got 3", 1),
            ("append([])\n", "append() takes 2 arguments, got 1", 1),
            ("values = []\nappend(values, values)\n", "list mutation would create a reference cycle", 2),
            ("a = []\nb = [a]\nappend(a, b)\n", "list mutation would create a reference cycle", 3),
            ("a = []\nb = [a]\nb[0] = b\n", "list mutation would create a reference cycle", 3),
            ("a = []\nalias = a\nb = [alias]\nappend(a, b)\n", "list mutation would create a reference cycle", 4),
        )
        for source, message, line in cases:
            with self.subTest(source=source):
                self.assert_native_differential(source, message, line)

    def test_native_reports_undefined_names_during_semantic_analysis(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "program.rol"
            path.write_text("print(missing)\n", encoding="utf-8")
            result = subprocess.run(
                [
                    str(COMPILER),
                    "build-native",
                    str(path),
                    "-o",
                    str(Path(directory) / "program"),
                ],
                text=True,
                capture_output=True,
                check=False,
            )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("semantic error[undefined-name]", result.stderr)
        self.assertIn("undefined name 'missing'", result.stderr)
        self.assertIn(":1:7:", result.stderr)

    def test_native_backend_executes_lists_without_vm_fallback(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "program.rol"
            path.write_text("values = [1]\nprint(values[0])\n", encoding="utf-8")
            for options in ([], ["--opt"]):
                executable = Path(directory) / (
                    "program-opt" if options else "program"
                )
                result = subprocess.run(
                    [
                        str(COMPILER),
                        "build-native",
                        str(path),
                        "-o",
                        str(executable),
                        *options,
                    ],
                    text=True,
                    capture_output=True,
                    check=False,
                )
                self.assertEqual(result.returncode, 0, result.stderr)
                native = subprocess.run(
                    [str(executable)],
                    text=True,
                    capture_output=True,
                    check=False,
                )
                self.assertEqual(native.returncode, 0, native.stderr)
                self.assertEqual(native.stdout, "1\n")

    def test_run_ir_vm_preserves_runtime_errors_and_source_locations(self):
        source = "print(1 // 0)\n"
        for options in ((), ("--opt",)):
            with self.subTest(options=options):
                result = self.run_source(source, "run-ir-vm", *options)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("division by zero", result.stderr)
                self.assertIn("line 1:", result.stderr)

    def test_run_ir_runs_semantic_validation_before_execution(self):
        result = self.run_source("print(missing)\n", "run-ir")
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "")
        self.assertIn("semantic error[undefined-name]", result.stderr)

    def test_run_ir_vm_runs_semantic_validation_before_execution(self):
        result = self.run_source("print(missing)\n", "run-ir-vm")
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "")
        self.assertIn("semantic error[undefined-name]", result.stderr)

    def test_ir_commands_share_parse_and_semantic_diagnostics(self):
        for source in (
            "if True:\nprint(1)\n",
            "print(missing)\n",
            "def add(value, value):\n    return value\n",
        ):
            with self.subTest(source=source):
                with tempfile.TemporaryDirectory() as directory:
                    path = Path(directory) / "program.rol"
                    path.write_text(source, encoding="utf-8")
                    results = [
                        subprocess.run(
                            [str(COMPILER), command, str(path)],
                            text=True,
                            capture_output=True,
                            check=False,
                        )
                        for command in ("ir", "run-ir", "run-ir-vm")
                    ]
                for result in results:
                    self.assertEqual(result.returncode, 1)
                    self.assertEqual(result.stdout, "")
                self.assertEqual(results[0].stderr, results[1].stderr)
                self.assertEqual(results[1].stderr, results[2].stderr)

    def test_ir_commands_keep_execution_engines_distinct(self):
        source = "print(1 // 0)\n"
        direct = self.run_source(source, "run-ir")
        generated = self.run_source(source, "run-ir-vm")
        ast_vm = self.run_source(source, "run")
        for result in (direct, generated, ast_vm):
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("division by zero", result.stderr)
        self.assertIn("IR runtime error in function", direct.stderr)
        self.assertIn("line 1:", generated.stderr)
        self.assertIn("line 1:", ast_vm.stderr)
        self.assertNotIn("IR runtime error", generated.stderr)

    def test_build_native_runs_independently_and_matches_ir_engines(self):
        source = """\
def combine(a, b):
    return a * 10 + b
def factorial(n):
    if n <= 1:
        return 1
    return n * factorial(n - 1)
count = 3
while count > 0:
    if count == 2:
        print(combine(count, factorial(3)))
    count = count - 1
print(factorial(5))
print(1.5 + 2, 1 == 1.0, True == 1, "rol" + "ang")
print(False and (1 // 0), True or (1 // 0))
global_value = 7
def inspect(value):
    local_value = value + 0.5
    print(local_value, global_value)
    return local_value
print(inspect(1))
"""
        expected_engines = [
            self.run_source(source, "run-ir"),
            self.run_source(source, "run-ir-vm"),
        ]
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "program.rol"
            executable = Path(directory) / "program"
            path.write_text(source, encoding="utf-8")
            built = subprocess.run(
                [str(COMPILER), "build-native", str(path), "-o", str(executable)],
                text=True,
                capture_output=True,
                check=False,
            )
            self.assertEqual(built.returncode, 0, built.stderr)
            self.assertTrue(executable.is_file())
            native = subprocess.run(
                [str(executable)], text=True, capture_output=True, check=False
            )
            self.assertEqual(native.returncode, 0, native.stderr)

            optimized_executable = Path(directory) / "program-opt"
            optimized_build = subprocess.run(
                [
                    str(COMPILER),
                    "build-native",
                    str(path),
                    "-o",
                    str(optimized_executable),
                    "--opt",
                ],
                text=True,
                capture_output=True,
                check=False,
            )
            self.assertEqual(optimized_build.returncode, 0, optimized_build.stderr)
            optimized_native = subprocess.run(
                [str(optimized_executable)],
                text=True,
                capture_output=True,
                check=False,
            )
            self.assertEqual(optimized_native.returncode, 0, optimized_native.stderr)

            overwrite = subprocess.run(
                [str(COMPILER), "build-native", str(path), "-o", str(executable)],
                text=True,
                capture_output=True,
                check=False,
            )
            self.assertNotEqual(overwrite.returncode, 0)
            self.assertIn("refusing to overwrite", overwrite.stderr)

        for result in expected_engines:
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(native.stdout, result.stdout)
        self.assertEqual(optimized_native.stdout, native.stdout)

    def test_build_native_preserves_runtime_errors_and_source_locations(self):
        source = "print(1 // 0)\n"
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "program.rol"
            executable = Path(directory) / "program"
            path.write_text(source, encoding="utf-8")
            built = subprocess.run(
                [str(COMPILER), "build-native", str(path), "-o", str(executable)],
                text=True,
                capture_output=True,
                check=False,
            )
            self.assertEqual(built.returncode, 0, built.stderr)
            native = subprocess.run(
                [str(executable)], text=True, capture_output=True, check=False
            )
        interpreted = self.run_source(source, "run-ir")
        bytecode = self.run_source(source, "run-ir-vm")
        for result in (native, interpreted, bytecode):
            self.assertNotEqual(result.returncode, 0, result.stdout)
            self.assertIn("division by zero", result.stderr)
        self.assertIn("line 1:9", native.stderr)

    def test_build_native_preserves_string_values_across_calls_and_loops(self):
        source = """\
global_text = "global"
def decorate(value):
    local_text = value + "-local"
    return local_text
result = decorate(global_text)
count = 0
while count < 100:
    result = result + "x"
    count = count + 1
print(global_text, result)
"""
        expected = self.run_source(source, "run-ir")
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "strings.rol"
            executable = Path(directory) / "strings"
            path.write_text(source, encoding="utf-8")
            built = subprocess.run(
                [str(COMPILER), "build-native", str(path), "-o", str(executable)],
                text=True,
                capture_output=True,
                check=False,
            )
            self.assertEqual(built.returncode, 0, built.stderr)
            native = subprocess.run(
                [str(executable)], text=True, capture_output=True, check=False
            )

        self.assertEqual(native.returncode, 0, native.stderr)
        self.assertEqual(native.stdout, expected.stdout)
        self.assertEqual(native.stdout, "global global-local" + "x" * 100 + "\n")

    def test_build_native_works_from_relocated_compiler_package(self):
        source = """\
def combine(left, right):
    return left + right
print(combine(40, 2), 9007199254740993 > 9007199254740992.0)
"""
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            installation = root / "relocated"
            installation.mkdir()
            relocated_compiler = installation / "rolang"
            runtime_library = installation / "librolang_native_runtime.a"
            shutil.copy2(COMPILER, relocated_compiler)
            shutil.copy2(COMPILER.parent / runtime_library.name, runtime_library)
            self.assertFalse((installation / "src").exists())

            source_path = root / "program.rol"
            source_path.write_text(source, encoding="utf-8")
            executable = root / "standalone-program"
            built = subprocess.run(
                [
                    str(relocated_compiler),
                    "build-native",
                    str(source_path),
                    "-o",
                    str(executable),
                ],
                text=True,
                capture_output=True,
                check=False,
                timeout=30,
            )
            self.assertEqual(built.returncode, 0, built.stderr)
            self.assertTrue(executable.is_file())

            # The generated program has the runtime linked in and no longer
            # depends on the compiler's support archive.
            runtime_library.unlink()
            native = subprocess.run(
                [str(executable)],
                text=True,
                capture_output=True,
                check=False,
                timeout=15,
            )
            self.assertEqual(native.returncode, 0, native.stderr)
            self.assertEqual(native.stdout, "42 True\n")

            missing_support = subprocess.run(
                [
                    str(relocated_compiler),
                    "build-native",
                    str(source_path),
                    "-o",
                    str(root / "missing-support-program"),
                ],
                text=True,
                capture_output=True,
                check=False,
                timeout=30,
            )
            self.assertNotEqual(missing_support.returncode, 0)
            self.assertIn("native runtime support library is missing", missing_support.stderr)
            self.assertFalse((root / "missing-support-program").exists())

    def test_native_differential_integer_and_float64_edges(self):
        self.assert_native_differential(
            """\
print(9223372036854775807, -9223372036854775808)
print(-9223372036854775808 % -1)
print(-7 // 3, 7 // -3, -7 // -3)
print(-7 % 3, 7 % -3, -7 % -3)
print(9007199254740993 == 9007199254740992.0)
print(9007199254740993 > 9007199254740992.0)
print(9223372036854775807 < 9223372036854775808.0)
print(-9223372036854775808 == -9223372036854775808.0)
print(-0.0, -0.0 == 0.0, not -0.0)
print(5e-324 > 0.0)
print(-5.5 % 2.0, 5.5 % -2.0)
print(-7.5 // 2.0, 7.5 // -2.0)
print(True == True, False == False, True == False)
"""
        )

    def test_native_differential_runtime_errors_preserve_category_and_location(self):
        cases = (
            ("print(9223372036854775807 + 1)\n", "+", "integer overflow"),
            ("print(-9223372036854775808 - 1)\n", "-", "integer overflow"),
            ("print(3037000500 * 3037000500)\n", "*", "integer overflow"),
            ("print(-9223372036854775808 // -1)\n", "//", "integer overflow"),
            ("print(1 // 0)\n", "//", "division by zero"),
            ("print(1 % 0)\n", "%", "modulo by zero"),
            ("print(1.0 / 0.0)\n", "/", "division by zero"),
            ("print(1e308 * 1e308)\n", "*", "arithmetic result is not finite"),
            (
                "def add(value):\n    return value + 1\nadd(True)\n",
                "+",
                "numeric operation requires numbers",
            ),
            (
                "def less(left, right):\n    return left < right\nless(True, False)\n",
                "<",
                "numeric operation requires numbers",
            ),
        )
        for source, operator, error in cases:
            operation_line = next(
                line for line in source.splitlines() if operator in line
            )
            line_number = source.splitlines().index(operation_line) + 1
            location = (line_number, operation_line.rindex(operator) + 1)
            with self.subTest(source=source):
                self.assert_native_differential(source, error, location)

    def test_native_differential_dynamic_control_flow_and_short_circuit(self):
        self.assert_native_differential(
            """\
def safe(value):
    return value and (value or (1 // 0))
def choose(left, right):
    if left and right:
        return "both"
    else:
        if left or right:
            return "one"
        else:
            return "none"
def descend(value):
    if value <= 0:
        return 0
    return descend(value - 1) + 1
count = 0
total = 0
while count < 5:
    if count < 2:
        total = total + descend(count + 1)
    else:
        if count == 2 or count == 3:
            total = total + 10
        else:
            total = total + 100
    count = count + 1
print(safe(False), safe(True))
print(choose(False, False), choose(True, False), choose(True, True))
print(total, descend(8))
"""
        )

    def test_native_differential_runtime_limits_are_deterministic(self):
        self.assert_native_differential(
            "while True:\n    pass\n",
            "execution limit exceeded",
            ((1, 1), (1, 7)),
        )
        self.assert_native_differential(
            "def recurse():\n    return recurse()\nrecurse()\n",
            "maximum call depth exceeded",
            (2, 19),
        )

    def test_ir_command_prints_verified_ir_and_opt_flag_remains_scoped(self):
        source = 'print("ir-must-not-execute")\n'
        result = self.run_source(source, "ir")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(result.stdout.startswith("module "))
        self.assertIn("function @<module>#0()", result.stdout)
        self.assertIn('"ir-must-not-execute"', result.stdout)
        self.assertNotIn("\nir-must-not-execute\n", result.stdout)
        self.assertEqual(self.run_source(source, "run", "--opt").returncode, 2)
        self.assertEqual(self.run_source(source, "compile", "--opt").returncode, 2)

    def test_run_ir_differential_outputs_match_bytecode_vm(self):
        programs = [
            """\
def factorial(n):
    if n <= 1:
        return 1
    return n * factorial(n - 1)
print(factorial(6))
""",
            """\
value = 9007199254740993
print(value > 9007199254740992.0, 1 == 1.0, True == 1)
print(-7 // 3, 7 % -3, -5.5 % 2.0)
""",
            """\
def fail():
    return 1 // 0
print(False and fail(), True or fail())
count = 2
while count > 0:
    print("tick", count)
    count = count - 1
""",
            """\
def mark(value):
    print(value)
    return value
print(mark(1) + mark(2))
""",
        ]
        for source in programs:
            with self.subTest(source=source):
                bytecode = self.run_source(source, "run")
                interpreted = self.run_source(source, "run-ir")
                optimized = self.run_source(source, "run-ir", "--opt")
                self.assertEqual(bytecode.returncode, 0, bytecode.stderr)
                self.assertEqual(interpreted.returncode, 0, interpreted.stderr)
                self.assertEqual(optimized.returncode, 0, optimized.stderr)
                self.assertEqual(interpreted.stdout, bytecode.stdout)
                self.assertEqual(optimized.stdout, bytecode.stdout)

    def test_run_ir_differential_runtime_failures_match_bytecode_vm(self):
        cases = [
            ("print(1 / 0)\n", "division by zero"),
            ("print(9223372036854775807 + 1)\n", "integer overflow"),
            (
                "def add(value):\n    return value + 1\nprint(add(True))\n",
                "numeric operation requires numbers",
            ),
        ]
        for source, expected in cases:
            with self.subTest(source=source):
                bytecode = self.run_source(source, "run")
                interpreted = self.run_source(source, "run-ir")
                optimized = self.run_source(source, "run-ir", "--opt")
                self.assertNotEqual(bytecode.returncode, 0, bytecode.stdout)
                self.assertNotEqual(interpreted.returncode, 0, interpreted.stdout)
                self.assertNotEqual(optimized.returncode, 0, optimized.stdout)
                self.assertIn(expected, bytecode.stderr)
                self.assertIn(expected, interpreted.stderr)
                self.assertIn(expected, optimized.stderr)

    def test_check_accepts_nested_functions_and_valid_variable_usage(self):
        result = self.run_source(
            "value = 3\n"
            "def outer(parameter):\n"
            "    def inner(argument):\n"
            "        return argument\n"
            "    return inner(parameter)\n"
            "print(outer(value))\n",
            "check",
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(result.stdout.endswith("/program.rol: syntax OK\n"))

    def test_semantic_check_does_not_gate_run_or_compile(self):
        source = "def add(a, b):\n    return a + b\nadd(1)\n"
        checked = self.run_source(source, "check")
        self.assertNotEqual(checked.returncode, 0)

        executed = self.run_source(source)
        self.assertNotEqual(executed.returncode, 0)
        self.assertIn("takes 2 argument(s), got 1", executed.stderr)

        compiled = self.run_source(source, "compile")
        self.assertEqual(compiled.returncode, 0, compiled.stderr)
        self.assertIn("compiled ", compiled.stdout)

    def test_not_has_lower_precedence_than_comparisons(self):
        self.assert_runs(
            """\
print(not 1 == 2)
print(not 1 < 2)
print(-2 ** 2)
""",
            ["True", "False", "-4"],
        )

    def test_equality_compares_values_without_stringification(self):
        self.assert_runs(
            """\
print(None == "None")
print(1 == "1")
print(True == "True")
print(True == 1)
print(1 == 1.0)
print(True == False)
""",
            ["False", "False", "False", "False", "False", "False"],
        )

    def test_boolean_arithmetic_and_ordering_fail_at_runtime_and_check(self):
        for expression in (
            "True + 1",
            "False - 1",
            "True * 2",
            "True / 2",
            "True // 2",
            "True % 2",
            "True ** 2",
            "-True",
            "+False",
            "True < 1",
            "False >= False",
        ):
            with self.subTest(expression=expression):
                self.assert_fails(f"print({expression})\n", "numeric operation requires numbers")

        for source in (
            "print(True + 1)\n",
            "print(False - 1)\n",
            "print(True * 2)\n",
            "print(True / 2)\n",
            "print(True // 2)\n",
            "print(True % 2)\n",
            "print(True ** 2)\n",
            "print(-True)\n",
            "print(+False)\n",
            "print(True < 1)\n",
            "print(False >= False)\n",
        ):
            with self.subTest(source=source):
                self.assert_fails(source, "semantic error[invalid-operator]", "check")

        self.assert_runs(
            "value = True\nprint(value == True, value == 1)\n",
            ["True False"],
        )
        self.assert_fails(
            "value = True\nprint(value + 1)\n",
            "numeric operation requires numbers",
        )
        self.assert_fails(
            "value = True\nprint(value + 1)\n",
            "semantic error[invalid-operator]",
            "check",
        )

    def test_integer_float_runtime_arithmetic_and_boundaries(self):
        self.assert_runs(
            """\
print(4)
print(4.0)
print(4e0)
print(9223372036854775807)
print(-9223372036854775808)
print(1 + 2)
print(1.5 + 2.25)
print(1 + 0.5)
print(-7 // 3, -7 % 3)
print(2 ** 10, 2 ** -2, 1 / 2)
""",
            [
                "4",
                "4",
                "4",
                "9223372036854775807",
                "-9223372036854775808",
                "3",
                "3.75",
                "1.5",
                "-3 2",
                "1024 0.25 0.5",
            ],
        )
        self.assert_fails(
            "print(9223372036854775807 + 1)\n",
            "integer overflow",
        )
        self.assert_fails(
            "print(9223372036854775808)\n",
            "integer literal out of range",
            "check",
        )
        self.assert_fails("print(1 // 0)\n", "division by zero")
        self.assert_fails("print(-9223372036854775808 // -1)\n", "integer overflow")

    def test_exact_mixed_int_float_comparisons(self):
        self.assert_runs(
            """\
print(9007199254740993 == 9007199254740992.0)
print(9007199254740993 > 9007199254740992.0)
print(-9007199254740993 < -9007199254740992.0)
print(9223372036854775807 < 9223372036854775808.0)
print(9223372036854775807 == 9223372036854775807.0)
print(9223372036854775807 > 9223372036854774784.0)
print(-9223372036854775808 == -9223372036854775808.0)
print(-9223372036854775808 > -9223372036854777856.0)
print(1 < 1.5, 2 > 1.5, -1 > -1.5)
print(0 == -0.0, 0 <= -0.0, 0 >= -0.0)
print(9007199254740993 >= 9007199254740992.0, 9007199254740992 <= 9007199254740992.0)
print(-9223372036854775808 / -1 == 9223372036854775808.0)
""",
            [
                "False",
                "True",
                "True",
                "True",
                "False",
                "True",
                "False",
                "True",
                "True True True",
                "False True True",
                "True True",
                "True",
            ],
        )

    def test_integer_arithmetic_boundary_errors_and_floor_rules(self):
        self.assert_runs(
            """\
print(-9223372036854775808 % -1)
print(-7 // 3, 7 // -3, -7 // -3)
print(-7 % 3, 7 % -3, -7 % -3)
print(2 ** -1, 1 ** -20)
""",
            ["0", "-3 -3 2", "2 -2 -1", "0.5 1"],
        )
        for expression in (
            "9223372036854775807 + 1",
            "-9223372036854775808 + -1",
            "9223372036854775807 - -1",
            "-9223372036854775808 - 1",
            "-9223372036854775808 * -1",
            "-9223372036854775808 * 2",
            "3037000500 * 3037000500",
            "-(-9223372036854775808)",
            "2 ** 63",
            "-9223372036854775808 // -1",
        ):
            with self.subTest(expression=expression):
                self.assert_fails(f"print({expression})\n", "integer overflow")
        self.assert_fails("print(1 // 0)\n", "division by zero")
        self.assert_fails("print(1 % 0)\n", "modulo by zero")
        self.assert_fails("print(0 ** -1)\n", "arithmetic result is not finite")

    def test_float64_edges_and_runtime_errors(self):
        self.assert_runs(
            """\
print(-1.25, 1.25)
print(5e-324 > 0.0, 1e308 < 1.7e308)
print(-0.0, -0.0 == 0.0, not -0.0)
print(-5.5 % 2.0, 5.5 % -2.0)
print(-7.5 // 2.0, 7.5 // -2.0)
""",
            [
                "-1.25 1.25",
                "True True",
                "-0 True True",
                "-1.5 1.5",
                "-4 -4",
            ],
        )
        for expression in (
            "1e308 + 1e308",
            "-1e308 - 1e308",
            "1e308 * 1e308",
            "1.0 / 0.0",
            "(-1.0) ** 0.5",
        ):
            with self.subTest(expression=expression):
                self.assert_fails(
                    f"print({expression})\n",
                    "division by zero" if expression == "1.0 / 0.0"
                    else "arithmetic result is not finite",
                )

    def test_float64_display_is_shortest_round_trip(self):
        self.assert_runs(
            """\
print(0.1, 1.2345678901234567, 5e-324)
print(1.7976931348623157e308)
print(-0.0)
""",
            [
                "0.1 1.2345678901234567 5e-324",
                "1.7976931348623157e+308",
                "-0",
            ],
        )

    def test_supported_string_escapes(self):
        self.assert_runs(
            r'''print("quote: \" slash: \\")''' + "\n",
            ['quote: " slash: \\'],
        )
        self.assert_runs(
            r'''print("line one\nline two\ttab")''' + "\n",
            ["line one", "line two\ttab"],
        )

    def test_tabs_are_rejected_in_indentation(self):
        self.assert_fails("if True:\n\tpass\n", "tabs are not allowed in indentation", "check")

    def test_inconsistent_indentation_and_mixed_tabs_and_spaces(self):
        self.assert_fails(
            "if True:\n    pass\n  pass\n",
            "inconsistent indentation",
            "check",
        )
        self.assert_fails(
            "if True:\n \tpass\n",
            "tabs are not allowed in indentation",
            "check",
        )

    def test_delimiters_and_malformed_literals_report_locations(self):
        self.assert_fails("print(1))\n", "unmatched ')'", "check")
        self.assert_fails("print(1\n", "unclosed '('", "check")
        self.assert_fails("print(1.2.3)\n", "malformed numeric literal", "check")
        self.assert_fails("print(1e)\n", "malformed numeric literal", "check")
        self.assert_fails("print(1e+)\n", "malformed numeric literal", "check")
        self.assert_fails('print("bad\\q")\n', "invalid escape sequence", "check")
        self.assert_fails('print("incomplete\\\n', "incomplete escape sequence", "check")
        self.assert_fails('print("unterminated)\n', "unterminated string literal", "check")
        self.assert_fails("def duplicate(value, value):\n    pass\n", "duplicate parameter", "check")

    def test_parser_reports_unexpected_token_and_empty_block(self):
        self.assert_fails("print(,)\n", "expected expression", "check")
        self.assert_fails("if True:\n", "expected an indented block", "check")
        result = self.run_source("print(,)\n", "check")
        self.assertRegex(result.stderr, r"1:7: expected expression")
        result = self.run_source("print(1)\nprint(,)\n", "check")
        self.assertRegex(result.stderr, r"2:7: expected expression")

    def test_runtime_errors_include_source_line(self):
        self.assert_fails("print(1 / 0)\n", "line 1:9: division by zero")
        self.assert_fails("def add(a, b):\n    return a + b\nadd(1)\n", "takes 2 argument(s), got 1")
        self.assert_fails("print(1 % 0)\n", "modulo by zero")
        result = self.run_source("print(1)\nprint(2 / 0)\n")
        self.assertRegex(result.stderr, r"line 2:9: division by zero")

    def test_non_finite_arithmetic_results_are_errors(self):
        for expression in (
            "1e308 + 1e308",
            "-1e308 - 1e308",
            "1e308 * 1e308",
            "1 / 1e-320",
            "(-1) ** 0.5",
            "10.0 ** 10000",
        ):
            with self.subTest(expression=expression):
                self.assert_fails(
                    f"print({expression})\n",
                    "arithmetic result is not finite",
                )


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])
