# Phase 5A: Capability and Performance Baseline

This assessment records what the current C++17 Rolang implementation and its
tests demonstrate. It is a baseline, not a performance claim or a language
specification.

## Capability matrix

| Area | Status | Evidence and limits |
|---|---|---|
| Variables and expressions | Implemented and tested | Assignment, arithmetic, comparisons, Boolean short-circuiting, `if`, `while`, and `pass` are parsed and executed. See [frontend.cpp](../src/frontend.cpp), [backend.cpp](../src/backend.cpp), and [test_cpp.py](../tests/test_cpp.py). |
| Functions and recursion | Implemented and tested | Positional parameters, returns, nested/recursive calls, argument-count checking, and call-depth limits exist across the VM, IR paths, and native runtime. See [semantic_analyzer.cpp](../src/semantic/semantic_analyzer.cpp), [ir_interpreter.cpp](../src/ir/ir_interpreter.cpp), [native_runtime.cpp](../src/native/native_runtime.cpp), and [test_cpp.py](../tests/test_cpp.py). |
| Types and type checking | Partially implemented | The semantic checker infers a small set of literal/expression types and diagnoses selected invalid operations and known call arity. Most variables and function results remain dynamic; there are no declarations, generics, or comprehensive static guarantees. See [semantic_types.hpp](../src/semantic/semantic_types.hpp), [type_checker.cpp](../src/semantic/type_checker.cpp), and [semantic_tests.cpp](../tests/semantic_tests.cpp). |
| Strings and collections | Partially implemented | Strings have runtime values, display, equality, and concatenation. There are no list/map/tuple values, indexing, or collection operations. See [backend.hpp](../src/backend.hpp), [backend.cpp](../src/backend.cpp), and the supported syntax in [README.md](../README.md). |
| Modules and imports | Not implemented | The parser has no import/module syntax; a source file is prepared as one module. |
| File and system operations | Not implemented in Rolang programs | The compiler CLI reads/writes files, but the language runtime exposes no file, filesystem, process, or OS API. The only registered language builtin is `print`, in [semantic_analyzer.cpp](../src/semantic/semantic_analyzer.cpp). |
| Error handling | Partially implemented | Compile-time diagnostics include locations; runtime failures are reported by the host runtime. There is no language-level exception handling or recoverable error type. See [semantic_types.hpp](../src/semantic/semantic_types.hpp), [main.cpp](../src/main.cpp), and [native_runtime.cpp](../src/native/native_runtime.cpp). |
| Memory management | Partially implemented | C++ ownership manages VM values. Native string/function objects are retained in a process-lifetime arena, not garbage-collected or reclaimed during execution. See [native_runtime.cpp](../src/native/native_runtime.cpp). |
| Concurrency | Not implemented | No language concurrency primitives or runtime scheduler are present. |
| Standard library | Partially implemented | The language exposes `print`; no general-purpose library for collections, IO, paths, or processes is present. |
| Native code generation | Partially implemented | `build-native` emits x86-64 Linux/System V AMD64 assembly for supported, verified IR shapes and links a standalone executable. Unsupported IR is diagnosed; this is not a complete backend for every language feature or target. See [native_backend.cpp](../src/native/native_backend.cpp), [native_backend_tests.cpp](../tests/native_backend_tests.cpp), and [README.md](../README.md). |
| ARM64 support | Not implemented | The native backend explicitly accepts x86-64 Linux/System V AMD64 only. |
| Compiler self-hosting | Not implemented | The compiler and runtime are C++17; Rolang has no compiler implementation or bootstrap chain. |

The IR also has a verifier, direct interpreter, VM lowering, and a tested
optimizer pipeline (constant folding/propagation, control-flow simplification,
trivial Phi elimination, and dead-code elimination). These are useful compiler
infrastructure, not evidence that the language is general-purpose or
self-hosting. See [ir.hpp](../src/ir/ir.hpp), [ir_optimizer.hpp](../src/ir/ir_optimizer.hpp),
[ir_interpreter_tests.cpp](../tests/ir_interpreter_tests.cpp), and
[ir_optimizer_tests.cpp](../tests/ir_optimizer_tests.cpp).

## Benchmark design and reproduction

The runnable suite is `make benchmark` (requires Python 3 and `g++`). It builds
the C++ engine harness, runs one warmup and seven timed repetitions by default,
validates every workload's output, and reports the median and min/max range
(plus raw samples and IQR in JSON). For example:

```sh
make benchmark BENCHMARK_ARGS="--runs 7 --warmups 1 --json-out /tmp/rolang-phase5a.json"
```

Workloads:

* `sum_loop`: sum integers from 0 through 49,999, result `1249975000`.
  Rolang uses a `while` loop; C++ uses a `for` loop and receives the count as a
  runtime argument.
* `fibonacci`: recursive Fibonacci at 20, result `6765`. Both versions use the
  same recursive definition; C++ receives 20 at runtime while Rolang's source
  uses a literal.

The C++ reference programs use `g++ -std=c++17 -O2 -Wall -Wextra -Wpedantic`.
Native Rolang executables use `g++ -std=c++17 -O2`; `--opt` enables the existing
IR optimizer before native code generation, not a different native compiler
optimization level. Every external execution measurement includes process
startup. The in-process harness separates tokenization/parsing, AST bytecode
compilation, IR preparation, optimized IR preparation, IR-to-bytecode lowering,
and execution in the AST bytecode VM, IR bytecode VM, and direct IR interpreter.
The in-process execution samples exclude compilation/setup and create a fresh
VM/interpreter for each sample.

Peak RSS is sampled once per external process with Linux `wait4`/`ru_maxrss`;
it includes loader/runtime memory and is not a repeated statistic. Other
platforms report it as unavailable. Times are not pass/fail thresholds.

## Measurements

Recorded on Linux 6.8.0-1073-azure, x86-64, 2 logical CPUs, glibc 2.39;
GCC/g++ 13.3.0; GNU assembler and linker 2.42. Rolang was built with
`-std=c++17 -Wall -Wextra -Wpedantic -O2`. One external warmup and seven timed
repetitions were used. All benchmark runs checked the expected outputs above.
Values are median `[min–max]`; time tables show milliseconds unless otherwise
noted. These are measurements from this machine/run, not portable guarantees.

### External process measurements

| Workload | Rolang bytecode compile | IR prepare CLI, no opt / `--opt` | Native build, no opt / `--opt` | Native run, no opt / `--opt` | C++ compile | C++ run |
|---|---:|---:|---:|---:|---:|---:|
| Sum loop | 1.717 [1.690–1.826] | 1.715 [1.675–1.833] / 1.795 [1.748–2.022] | 79.299 [75.918–119.545] / 76.507 [76.134–82.929] | 8.933 [8.842–9.062] / 13.063 [8.946–15.969] | 363.138 [326.605–411.450] | 1.626 [1.521–1.707] |
| Fibonacci | 1.813 [1.733–1.899] | 1.721 [1.697–2.626] / 1.815 [1.776–1.959] | 77.821 [76.576–83.394] / 76.555 [75.753–77.714] | 4.635 [4.552–4.771] / 7.394 [6.128–8.488] | 384.773 [352.594–409.582] | 1.589 [1.516–1.681] |

Compiler startup (invoking `rolang` with no arguments, which prints usage and
returns its expected usage status) was 1.923 ms [1.556–2.394].
Native-build and C++ compile timings include process startup, compilation, and
linking. Their workloads, source sizes, and toolchains differ, so these numbers
are not a controlled comparison of compiler throughput.

### In-process engine measurements

All values are microseconds, median `[min–max]`. Parsing includes tokenization.
IR preparation includes the source preparation pipeline; optimized preparation
also runs the current optimizer.

| Stage | Sum loop | Fibonacci |
|---|---:|---:|
| Tokenize + parse | 4.157 [4.068–7.103] | 5.931 [5.750–9.669] |
| AST bytecode compilation | 1.603 [1.313–2.365] | 1.824 [1.674–2.805] |
| IR preparation | 21.139 [17.313–48.220] | 23.564 [22.713–35.587] |
| Optimized IR preparation | 67.346 [63.859–97.232] | 71.744 [68.218–113.102] |
| IR-to-bytecode lowering | 12.002 [11.391–14.698] | 13.044 [12.694–15.870] |
| AST bytecode VM execution | 10,882.500 [10,841.800–11,909.300] | 8,650.280 [8,544.370–8,761.840] |
| IR bytecode VM execution | 34,811.800 [34,467.900–36,230.000] | 28,675.300 [28,528.200–29,089.300] |
| Direct IR interpreter execution | 16,791.900 [16,564.800–17,156.800] | 14,954.300 [14,784.200–15,380.200] |

### Peak resident memory

One external execution sample per process; KiB (Linux `ru_maxrss`).

| Workload | Bytecode VM CLI | Direct IR CLI | IR bytecode VM CLI | Native executable (no opt / `--opt`) | C++ executable |
|---|---:|---:|---:|---:|---:|
| Sum loop | 13,604 | 13,604 | 13,604 | 13,592 / 13,604 | 13,608 |
| Fibonacci | 13,616 | 13,616 | 13,616 | 13,616 / 13,616 | 13,624 |

These coarse peak values are dominated by process/runtime loading on this host;
they do not imply equal per-value allocation behavior or steady-state memory.

## Interpretation and limitations

Both native optimization settings and both C++ versions produced the validated
answers. In these short, process-based runs, native Rolang wall times were
roughly 8.9 ms for the sum loop and 4.6 ms for Fibonacci without `--opt`;
the corresponding `--opt` samples were 13.1 ms and 7.4 ms. C++ was roughly
1.6 ms for both. Process startup is included and is a substantial fraction of
such short executions; this is not a general language-performance ratio. The
in-process timings expose large differences between execution paths for these
particular workloads, but do not measure end-to-end CLI latency. The noisy
min/max ranges, particularly for CLI build times, also show host scheduling
variation. No claim that `--opt` improves native performance follows from this
small sample.

The C++ programs are equivalent in result and algorithm, but not identical
source constructs (Rolang loop bound/input are literals, C++ gets arguments).
The benchmark suite covers only two small scalar workloads. It does not measure
large programs, compilation scaling, allocation-heavy programs, IO, throughput,
or concurrency. Peak RSS is a single coarse sample. A broader workload set and
less-contended, repeated host runs are needed before drawing optimization
conclusions.

## Recommended next milestones

1. **Core source-program data model:** add tested string operations and
   collections (at least list/map construction, indexing, mutation, and
   iteration). These are necessary for parsers, symbol tables, diagnostics,
   and practical application state.
2. **Modules and project compilation:** define import resolution, module
   boundaries, dependency ordering, and a reproducible multi-file build. This
   lets real programs and a future compiler be split into maintainable units.
3. **Practical standard library and recoverable errors:** provide file/path and
   process APIs needed by build tools, plus a language-level error-handling
   contract and tests for failure paths.
4. **Bootstrap infrastructure:** implement a small Rolang compiler frontend
   and bytecode/IR path in Rolang, run it with the current C++ compiler, then
   compare stage-1 and stage-2 compiler outputs and behavior. Keep the existing
   C++ toolchain as a known-good bootstrap until reproducibility is established.
5. **Evidence-driven optimization:** expand representative benchmarks first;
   use them to identify measured bottlenecks before adding optimizer passes or
   promising performance targets.

Self-hosting is currently blocked less by missing optimizer passes than by the
absence of collections, string processing, modules, file IO, and a bootstrap
test process. Completing those foundations will let the team express and test
more of the compiler in Rolang without replacing the functioning C++ compiler
prematurely.
