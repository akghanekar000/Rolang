#pragma once

#include <cstdint>

namespace rolang::native {

enum class NativeTag : std::uint64_t {
    Uninitialized,
    Null,
    Int64,
    Float64,
    Boolean,
    String,
    List,
    Function,
    BuiltinPrint,
    BuiltinLen,
    BuiltinAppend
};

struct NativeValue {
    std::uint64_t tag = static_cast<std::uint64_t>(NativeTag::Uninitialized);
    std::uint64_t payload = 0;
};

using NativeFunction = void (*)(NativeValue*, const NativeValue*,
                                std::uint64_t, int, int);

extern "C" {
// Resets per-execution counters. Runtime-owned values remain alive until process
// shutdown so that copied NativeValue payloads cannot become dangling.
void rolang_native_reset();
void rolang_native_tick(int line, int column);
void rolang_native_enter(const char* name, std::uint64_t argument_count,
                         std::uint64_t expected_count, int call_line,
                         int call_column);
void rolang_native_load(NativeValue* result, const NativeValue* local,
                        const NativeValue* global, const char* name,
                        int line, int column);
void rolang_native_string(NativeValue* result, const char* bytes,
                          std::uint64_t length);
void rolang_native_make_list(NativeValue* result, const NativeValue* elements,
                             std::uint64_t count, int line, int column);
void rolang_native_index_get(NativeValue* result, const NativeValue* list,
                             const NativeValue* index, int line, int column);
void rolang_native_index_set(const NativeValue* list, const NativeValue* index,
                             const NativeValue* value, int line, int column);
void rolang_native_make_function(NativeValue* result, NativeFunction function,
                                 const char* name);
void rolang_native_unary(NativeValue* result, const NativeValue* operand,
                         const char* operation, int line, int column);
void rolang_native_binary(NativeValue* result, const NativeValue* left,
                          const NativeValue* right, const char* operation,
                          int line, int column);
int rolang_native_truthy(const NativeValue* value, int line, int column);
void rolang_native_call(NativeValue* result, const NativeValue* callee,
                        const NativeValue* arguments, std::uint64_t count,
                        int line, int column);
[[noreturn]] void rolang_native_trap(const char* message, int line,
                                     int column);
}

} // namespace rolang::native
