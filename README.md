# Rolang and Rolange

Rolang is a small, dynamically typed, Python-inspired language. Rolange is its compiler toolchain, implemented in C++17 (with C-compatible concepts where useful): an indentation-aware lexer, recursive-descent/Pratt parser, AST, semantic analyzer, IR inspection path, bytecode compiler, and stack virtual machine.

This is an evolving language implementation, not Python itself and not yet a production optimizing or native-code compiler. C++ is used for the compiler/runtime implementation; Rolang source programs use `.rol` files.

## Build and use

Requirements: a C++17 compiler (`g++` or `clang++`) and Make.

```sh
make
./build/rolang check examples/hello.rol
./build/rolang tokens examples/hello.rol
./build/rolang ast examples/hello.rol
./build/rolang ir examples/hello.rol
./build/rolang ir examples/hello.rol --opt
./build/rolang compile examples/hello.rol -o hello.rbc
./build/rolang run examples/hello.rol
./build/rolang run-ir examples/hello.rol
./build/rolang run-ir examples/hello.rol --opt
./build/rolang run-ir-vm examples/hello.rol
./build/rolang run-ir-vm examples/hello.rol --opt
./build/rolang build-native examples/hello.rol -o hello
./build/rolang build-native examples/hello.rol -o hello-opt --opt
make test
make benchmark
```

IR optimization transforms the compiler's intermediate representation before inspection or execution; it is not native machine-code optimization. The IR commands verify the lowered IR, and `--opt` runs the optimization pipeline before execution or inspection. Use `ir --opt` to inspect optimized IR, `run-ir --opt` to execute it in the direct IR interpreter, or `run-ir-vm --opt` to execute optimized IR after lowering it to VM bytecode. Without `--opt`, both execution commands use unoptimized IR. The optimizer preserves failing operations when folding could change runtime errors.

`make benchmark` runs repeated, output-checked Rolang and equivalent C++ workloads, reports timing distributions and (on Linux) peak RSS, and does not use timing thresholds. See [the Phase 5A capability and performance baseline](docs/PHASE5A_CAPABILITY_AND_PERFORMANCE_BASELINE.md) for the current source-backed capability matrix, measured results, methodology, limitations, and next priorities.

`run` continues to compile the AST directly to bytecode and execute it in the Rolange VM. `run-ir-vm` is a separate path: it lowers and verifies IR, converts IR temporaries to private VM variables, and runs the resulting bytecode in the same VM. Phi values are copied on the actual predecessor edge, including conditional edges and loop backedges. `run-ir` remains the direct IR interpreter path. `compile` continues to write a readable, versioned bytecode listing; it is not a serialized executable.

`build-native` is a separate native-code path. It prepares and verifies IR, optionally applies the existing optimizer with `--opt`, emits GNU x86-64 assembly, and uses `g++` to assemble and link a standalone executable. The current native target is Linux x86-64 with the System V AMD64 ABI and requires GNU `g++`, GNU `as`, and GNU `ld`. Native code uses tagged values and C++ runtime helpers backed by the existing `ValueOperations` for language arithmetic, comparisons, truthiness, display, and mutable-list operations; it does not dispatch the generated program through the Rolang VM. Lists, indexing, mutation, and the `len`/`append` built-ins are supported, including nested values and shared aliases. The implementation supports the current verified scalar, list, variable, call, function, Phi, and control-flow instructions, except for entry-block Phi nodes and Phi nodes that are not in the leading instruction sequence of a non-entry block. Unsupported targets, invalid IR, and unsupported IR shapes fail with diagnostics rather than falling back to another engine. The command refuses to overwrite an existing output path.

The generated executable is standalone. The relocatable `build-native` compiler locates `librolang_native_runtime.a` beside its own executable; distribute that archive with the compiler. If it is missing or unreadable, native generation fails with a diagnostic rather than falling back to source paths or the VM. Native runtime strings, list wrappers, and function allocations are owned by a process-lifetime arena and released at process shutdown; list wrappers hold shared pointers to the common Rolang list objects, preserving identity across copies and runtime reset. Resetting execution counters intentionally retains arena allocations so existing copied tagged values remain valid. This is not garbage collection: unreachable values are not reclaimed during execution.

## Example

```python
# Indentation defines blocks; semicolons are not required.
def factorial(n):
    if n <= 1:
        return 1
    return n * factorial(n - 1)

print("factorial:", factorial(5))
```

The supported initial grammar includes function definitions and positional parameters, `return`, `if`/`else`, `while`, `pass`, name and list-index assignment, nested and recursive calls, numeric and string literals, mutable list literals and indexing, `True`, `False`, `None`, arithmetic (`+ - * / // % **`), comparisons, short-circuiting `and`/`or`, unary operators, and parentheses. `and` and `or` short-circuit and always return a boolean; they do not return either original operand. `not` binds less tightly than comparisons; exponentiation binds more tightly than unary `+` and `-`. Calls and function definitions accept a trailing comma. The built-ins `print`, `len`, and `append` are available. Indentation uses spaces; tabs in leading indentation are rejected. `for`, imports, classes, comprehensions, exceptions, and full Python compatibility are not implemented.

See [docs/LANGUAGE_SPEC.md](docs/LANGUAGE_SPEC.md) for the current C++ compiler's syntax and behavior, and [docs/SEMANTICS_DECISIONS.md](docs/SEMANTICS_DECISIONS.md) for language-design questions that remain open.
The proposed, not-yet-approved Version 1 contract is in
[docs/V1_SEMANTICS_PROPOSAL.md](docs/V1_SEMANTICS_PROPOSAL.md).
The runtime value and type architecture record is in
[docs/PHASE2_RUNTIME_VALUE_ARCHITECTURE.md](docs/PHASE2_RUNTIME_VALUE_ARCHITECTURE.md).

## Compiler architecture

- `src/frontend.cpp`: source-position-aware lexer with `NEWLINE`, `INDENT`, and `DEDENT`; AST and parser.
- `src/frontend.hpp`: tokens and AST interface.
- `src/ir/`: typed IR data model, AST lowering, verification, formatting, and direct interpretation.
- `src/ir/ir_bytecode_backend.cpp`: verified IR-to-bytecode lowering for execution in the existing VM.
- `src/native/`: Linux x86-64/System V native assembly backend and its tagged-value runtime helpers.
- `src/backend.cpp`: AST-to-bytecode compiler, readable bytecode emitter, and bytecode VM.
- `src/backend.hpp`: bytecode and runtime interface.
- `src/main.cpp`: CLI driver (`tokens`, `ast`, `check`, `ir`, `compile`, `run`, `run-ir`, `run-ir-vm`, `build-native`).

The existing `src/*.c` and `rolange.py` are early prototypes retained for history/reference; the Makefile builds the C++17 implementation above. Run the C++ compiler smoke and regression tests with `make test` (requires Python 3 for the test runner).
