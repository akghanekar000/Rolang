# Rolang Semantics Decisions

This register tracks decisions for the Version 1 language contract. The
[current implementation specification](LANGUAGE_SPEC.md) documents observable
C++ behavior; the [Version 1 proposal](V1_SEMANTICS_PROPOSAL.md) retains
proposals for areas not yet approved.

## Approval register

| Topic | Proposal | Status |
| --- | --- | --- |
| Function locals and global writes | Local-by-default bindings; globals remain readable; a function must declare `global name` to modify that module global. The declaration applies function-wide. A local assigned anywhere is unbound until assigned. | **Approval required** |
| Nested functions | Retain nested definitions but do not capture enclosing locals (no closures in V1). | **Approval required** |
| Dynamic typing | Keep V1 dynamically typed; defer optional annotations and static checking. | Proposed direction; annotation syntax/model deferred |
| `and` and `or` | Short-circuit and return Booleans; retain current truthiness. | Proposed direction; approve truthiness details |
| Integer and float values | Distinct Int64/Float64 values; signed 64-bit integers with checked overflow. | **Approved and implemented in Phase 2E** |
| Equality | Strictly type-aware; different runtime types compare unequal. | **Approved and implemented in Phase 2E** |
| Function calls | Exact positional argument count; defer defaults and keyword arguments. | Proposed direction |
| Loop control | Add `break` and `continue` for the innermost `while`; reject outside loops. | Proposed direction |
| Recursion safety | Retain the current 128 active-call and 1,000,000-instruction-per-run limits. | **Approval required** whether these are V1 guarantees |
| Runtime exceptions | Keep failures fatal and source-located; defer structured, catchable exceptions. | Proposed direction; future feature requires a separate design |
| Division and modulo | `/` returns Float64; `//` floors; Int64 remainder follows divisor sign; Float64 remainder uses `fmod`. | **Approved and implemented in Phase 2E** |

## Current C++ runtime choices

The C++17 runtime implements the approved Phase 2E numeric contract.
Integer spellings without a decimal point or exponent are Int64; decimal or
exponent spellings are finite Float64. It accepts the minimum Int64 only
through its unary-negative source spelling and rejects other out-of-range
integer literals. Int64 arithmetic is checked. `/` returns Float64; `//`
uses floor division; Int64 `%` follows the divisor-sign rule; Float64 `%`
retains `fmod`. Mixed arithmetic promotes Int64/Float64 to Float64, while
mixed relational comparisons remain exact. Boolean is non-numeric, and
equality requires matching types. Float64 values must be finite and display
using deterministic shortest round-trip formatting.

## Phase 6A list behavior

The current C++ implementation uses mutable, shared-identity lists with
Int64-only nonnegative indices. Negative and out-of-range indices fail;
`len` returns Int64 and `append` returns `None`. Empty lists are falsey.
List equality is identity equality, including when lists are nested. To avoid
reference-count cycles, mutation that would create a list cycle fails. These
rules are specified and tested in [LANGUAGE_SPEC.md](LANGUAGE_SPEC.md); they
are current implementation semantics, not an assertion that all remaining
Version 1 decisions are approved.

## Numeric V1 review

The table records approved rules alongside observed behavior.

| Topic | Current C++ behavior | Approved V1 rule | Approval required? |
| --- | --- | --- | --- |
| Integer/float equality | Types must match; `1 == 1.0` and `True == 1` are false. | Retain strict type-aware equality; Float64 equality uses binary64 equality, including signed-zero equality. | No; approved. |
| Mixed arithmetic | Int64 and Float64 promote to Float64; Boolean operands are rejected; precision may be lost. | Retain promotion and document precision loss. Comparisons must not reuse this conversion. | No; approved. |
| `/` | Returns Float64 for numeric operands; positive or negative zero divisors fail. | Retain. | No; approved. |
| `//` | Int64 pairs use checked floor division and return Int64; any Float64 operand uses floating floor and returns Float64. | Retain. | No; approved. |
| Integer `%` | Divisor-sign floor remainder; zero fails; `INT64_MIN % -1` safely returns zero. | Retain. | No; approved. |
| Float64 `%` | Uses `fmod`; remainder sign follows dividend; zero fails. | Retain. | No; approved. |
| Negative integer exponent | Returns Float64 via `pow`; zero to a negative exponent and non-finite results fail. | Retain; results follow binary64 precision. | No; approved. |
| Boolean arithmetic | Arithmetic, unary numeric operators, and numeric ordering reject Booleans; equality is only true for matching Boolean values. | Retain Boolean as a distinct non-numeric type. | No; approved. |
| Integer overflow | Checked signed-64-bit operations fail, including negation, powers, and `INT64_MIN // -1`; no signed overflow is intended. | Retain checked arithmetic. | No; approved. |
| Infinity and NaN | Float64 construction/literals and arithmetic reject non-finite values. | Retain finite-only values; NaN cannot enter through language/runtime value construction. | No; approved. |
| Conversion and precision | No conversion built-ins. Mixed arithmetic and `/` convert Int64 to Float64; mixed ordering is exact. | Retain; no implicit Boolean conversion. | No; approved. |
| Numeric display | Float64 uses `std::to_chars` general format with shortest round-trip output. | Retain deterministic formatting. | No; approved. |

V1 numeric regression coverage includes same-type and cross-type equality;
mixed-operation result types and precision loss; `/`, `//`, and `%` with
positive, negative, zero, mixed, and boundary operands; positive and negative
integer exponents; Boolean arithmetic and ordering; every checked overflow
boundary; finite-result errors and non-finite construction; literal rounding,
subnormal/underflow behavior, and exact comparisons; and display of integral
floats, exponents, subnormals, and signed zero. Additional cases may be added
as coverage evolves.

## Implementation boundary

The target remains the current C++17 frontend and bytecode VM. No Python
compiler replacement, unnecessary dependency, removal of unrelated
functionality, IR, or native-code generation is part of this proposal.
Changes to normative Version 1 behavior still require approval of the open
entries above and should be covered by the per-decision tests in
[V1_SEMANTICS_PROPOSAL.md](V1_SEMANTICS_PROPOSAL.md).
