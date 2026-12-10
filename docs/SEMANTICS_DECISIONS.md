# Rolang Semantics Decisions

This register tracks decisions for the proposed Version 1 language contract.
The [current implementation specification](LANGUAGE_SPEC.md) documents
observable C++ behavior; the [Version 1 proposal](V1_SEMANTICS_PROPOSAL.md)
describes the recommended future contract. Implementing behavior does not by
itself approve it as a normative language rule.

## Approval register

| Topic | Proposal | Status |
| --- | --- | --- |
| Function locals and global writes | Local-by-default bindings; globals remain readable; a function must declare `global name` to modify that module global. The declaration applies function-wide. A local assigned anywhere is unbound until assigned. | **Approval required** |
| Nested functions | Retain nested definitions but do not capture enclosing locals (no closures in V1). | **Approval required** |
| Dynamic typing | Keep V1 dynamically typed; defer optional annotations and static checking. | Proposed direction; annotation syntax/model deferred |
| `and` and `or` | Short-circuit and return Booleans; retain current truthiness. | Proposed direction; approve truthiness details |
| Integer and float values | Distinct Int64/Float64 values; signed 64-bit integers with checked overflow. | Implemented in the current C++ runtime; normative approval remains required for range, overflow, mixed operations, Boolean arithmetic, powers, and ordering |
| Equality | Strictly type-aware; different runtime types compare unequal. | **Approval required** |
| Function calls | Exact positional argument count; defer defaults and keyword arguments. | Proposed direction |
| Loop control | Add `break` and `continue` for the innermost `while`; reject outside loops. | Proposed direction |
| Recursion safety | Retain the current 128 active-call and 1,000,000-instruction-per-run limits. | **Approval required** whether these are V1 guarantees |
| Runtime exceptions | Keep failures fatal and source-located; defer structured, catchable exceptions. | Proposed direction; future feature requires a separate design |
| Division and modulo | Decide integer rounding and remainder-sign rules; explicitly decide whether to retain current float behavior. | **Approval required** |

## Current C++ runtime choices

Phase 2B implements integer spellings without a decimal point or exponent as
Int64 and decimal/exponent spellings as finite Float64. It accepts the minimum
Int64 only through its unary-negative source spelling and rejects other
out-of-range integer literals. Int64 addition, subtraction, multiplication,
negation, floor division, and nonnegative integer powers are checked. Int64
floor division rounds toward negative infinity, and the integer remainder
follows the divisor's sign. `/` returns Float64; mixed arithmetic promotes to
Float64; Float64 modulo retains `fmod`. Boolean numeric coercion and
cross-numeric equality/order are retained for compatibility. Booleans act as
Int64 values in arithmetic unless a Float64 operand promotes the operation.
Mixed Int64/Float64 comparisons now compare the exact mathematical values
without converting Int64 to Float64. These are explicit implementation
choices, not approval of the open Version 1 contract.

## Numeric V1 review

The table records observed C++ behavior separately from recommendations.
Nothing in the recommendation column is approved by implementation or by this
register; each row marked **Yes** needs an explicit V1 decision.

| Topic | Current C++ behavior | Recommended V1 rule | Approval required? |
| --- | --- | --- | --- |
| Integer/float equality | Int64, Float64, and Boolean compare numerically; mixed Int64/Float64 comparison is exact. `-0.0 == 0.0`. | Use type-aware equality as proposed in Decision 6: different types are unequal. For ordering, retain exact Int64/Float64 comparison and exclude Booleans unless separately approved. | Yes; equality changes `1 == 1.0` and `True == 1`, and ordering needs its own confirmation. |
| Mixed arithmetic | If either operand is Float64, numeric operands (including Booleans) convert to `double`; arithmetic returns Float64 and can lose Int64 precision. | Retain Float64 promotion, explicitly document precision loss, and keep comparisons exact rather than reusing arithmetic conversion. | Yes. |
| `/` | Always returns Float64, including Int64 inputs; zero divisors fail. | Always return Float64; reject either signed zero divisor. | Yes, as part of the numeric model. |
| `//` | Int64-only operands use checked floor division and return Int64. Any Float64 operand uses `floor(a / b)` and returns Float64. | Keep floor rounding for integer operands and the current floating path; specify result types and mixed conversion. | Yes. |
| Integer `%` | Uses divisor-sign floor remainder; zero fails; `INT64_MIN % -1` safely returns zero. | Keep the divisor-sign rule paired with floor division, with explicit zero and boundary behavior. | Yes. |
| Float64 `%` | Uses `fmod`; remainder sign follows the dividend; zero fails. Mixed operands use the Float64 path. | Preserve the current `fmod` behavior, as proposed in Decision 11. | Yes, before it becomes normative. |
| Negative integer exponent | Returns Float64 via `pow(double(base), double(exponent))`; zero to a negative exponent and non-finite results fail. | Keep Float64 results and finite-result errors; document rounding/precision limits for large operands or exponents. | Yes. |
| Boolean arithmetic | `True` and `False` act as 1 and 0 in arithmetic and ordering; mixed Float64 arithmetic promotes them. Numeric equality also accepts Booleans. | Treat Booleans as non-numeric; retain Boolean equality only between Booleans. | Yes; this is a compatibility change. |
| Integer overflow | Checked add, subtract, multiply, negation, nonnegative power, and `INT64_MIN // -1` fail; no signed overflow is intended. | Keep checked signed-64-bit arithmetic and source-located errors. | Yes, for the Int64 range and overflow policy. |
| Infinity and NaN | Literals and `Value::float64` reject non-finite values; non-finite arithmetic results fail. Comparison logic treats NaN as unordered, though it cannot enter through the runtime API. | Keep Float64 finite-only and reject non-finite results. Specify NaN comparison only if another ingress path is added. | Yes, for the finite-only contract. |
| Conversion and precision | No explicit conversion functions. Float literals parse to binary64; Int64-to-double conversion occurs for mixed arithmetic and `/`; mixed comparisons avoid that conversion. | Defer conversion built-ins; retain exact mixed comparisons and document unavoidable Float64 rounding, including literal underflow behavior. | Yes. |
| Numeric display | Float64 uses default formatting with 15 significant digits; it is not guaranteed round-trip-safe and may print `4.0` as `4`. | Prefer deterministic shortest round-trip Float64 formatting, distinguishing Float64 integral values if the language requires visible type fidelity. | Yes; display is observable output. |

### Tests required for numeric approval

Before declaring V1 conformance, cover same-type and cross-type equality;
mixed-operation result types and precision loss; `/`, `//`, and `%` with
positive, negative, zero, mixed, and boundary operands; positive and negative
integer exponents; Boolean arithmetic and ordering; every checked overflow
boundary; finite-result errors and non-finite construction; literal rounding,
subnormal/underflow behavior, and exact comparisons; and display of integral
floats, exponents, subnormals, and signed zero. Existing Phase 2C tests verify
current behavior and runtime boundaries, but do not approve these V1 choices.

## Implementation boundary

The target remains the current C++17 frontend and bytecode VM. No Python
compiler replacement, unnecessary dependency, removal of unrelated
functionality, IR, or native-code generation is part of this proposal.
Changes to normative Version 1 behavior still require approval of the open
entries above and should be covered by the per-decision tests in
[V1_SEMANTICS_PROPOSAL.md](V1_SEMANTICS_PROPOSAL.md).
