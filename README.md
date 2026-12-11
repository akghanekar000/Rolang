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
make test
```

IR optimization transforms the current compiler's intermediate representation before inspection or interpretation; it is not native machine-code optimization. Both IR commands verify the lowered IR, and `--opt` runs the constant-folding and conservative constant-propagation passes before verifying again. Use `ir --opt` to inspect optimized IR and `run-ir --opt` to execute it. Without `--opt`, both commands retain the unoptimized behavior. The optimizer folds safe literal unary, binary, and truthiness operations and propagates constants only within a basic block after an established constant store. Calls, control-flow merges, loop-carried values, and phi nodes are not folded or propagated across; failing constant operations are retained for runtime error behavior. `compile` continues to write a readable, versioned bytecode listing. `run` compiles source in memory and executes it in the Rolange VM; the IR commands do not replace that bytecode path, and native machine-code generation is future backend work.

## Example

```python
# Indentation defines blocks; semicolons are not required.
def factorial(n):
    if n <= 1:
        return 1
    return n * factorial(n - 1)

print("factorial:", factorial(5))
```

The supported initial grammar includes function definitions and positional parameters, `return`, `if`/`else`, `while`, `pass`, name assignment, nested and recursive calls, numeric and string literals, `True`, `False`, `None`, arithmetic (`+ - * / // % **`), comparisons, short-circuiting `and`/`or`, unary operators, and parentheses. `and` and `or` short-circuit and always return a boolean; they do not return either original operand. `not` binds less tightly than comparisons; exponentiation binds more tightly than unary `+` and `-`. Calls and function definitions accept a trailing comma. The built-in `print` accepts multiple values. Indentation uses spaces; tabs in leading indentation are rejected. Lists, `for`, imports, classes, comprehensions, exceptions, and full Python compatibility are not implemented.

See [docs/LANGUAGE_SPEC.md](docs/LANGUAGE_SPEC.md) for the current C++ compiler's syntax and behavior, and [docs/SEMANTICS_DECISIONS.md](docs/SEMANTICS_DECISIONS.md) for language-design questions that remain open.
The proposed, not-yet-approved Version 1 contract is in
[docs/V1_SEMANTICS_PROPOSAL.md](docs/V1_SEMANTICS_PROPOSAL.md).
The runtime value and type architecture record is in
[docs/PHASE2_RUNTIME_VALUE_ARCHITECTURE.md](docs/PHASE2_RUNTIME_VALUE_ARCHITECTURE.md).

## Compiler architecture

- `src/frontend.cpp`: source-position-aware lexer with `NEWLINE`, `INDENT`, and `DEDENT`; AST and parser.
- `src/frontend.hpp`: tokens and AST interface.
- `src/ir/`: typed IR data model, AST lowering, verification, formatting, and direct interpretation.
- `src/backend.cpp`: AST-to-bytecode compiler, readable bytecode emitter, and bytecode VM.
- `src/backend.hpp`: bytecode and runtime interface.
- `src/main.cpp`: CLI driver (`tokens`, `ast`, `check`, `ir`, `compile`, `run`, `run-ir`).

The existing `src/*.c` and `rolange.py` are early prototypes retained for history/reference; the Makefile builds the C++17 implementation above. Run the C++ compiler smoke and regression tests with `make test` (requires Python 3 for the test runner).
