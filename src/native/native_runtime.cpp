#include "native_runtime.hpp"

#include "../backend.hpp"

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace rolang::native {
namespace {

constexpr std::uint64_t instruction_limit = 1'000'000;
constexpr std::uint64_t recursion_limit = 128;

struct NativeFunctionObject {
    NativeFunction entry;
    std::string name;
    std::shared_ptr<rolang::Function> identity =
        std::make_shared<rolang::Function>();
};

struct NativeListObject {
    std::shared_ptr<rolang::List> value;
};

struct RuntimeState {
    std::uint64_t steps = 0;
    std::uint64_t call_depth = 0;
    std::vector<std::unique_ptr<std::string>> strings;
    std::vector<std::unique_ptr<NativeListObject>> lists;
    std::vector<std::unique_ptr<NativeFunctionObject>> functions;

    std::string* own_string(std::string value) {
        auto allocation = std::make_unique<std::string>(std::move(value));
        std::string* pointer = allocation.get();
        strings.push_back(std::move(allocation));
        return pointer;
    }

    NativeFunctionObject* own_function(NativeFunction entry,
                                       const char* name) {
        auto allocation = std::make_unique<NativeFunctionObject>();
        allocation->entry = entry;
        allocation->name = name;
        NativeFunctionObject* pointer = allocation.get();
        functions.push_back(std::move(allocation));
        return pointer;
    }

    NativeListObject* own_list(std::shared_ptr<rolang::List> value) {
        if (!value) throw std::runtime_error("list value is invalid");
        auto allocation = std::make_unique<NativeListObject>();
        allocation->value = std::move(value);
        NativeListObject* pointer = allocation.get();
        lists.push_back(std::move(allocation));
        return pointer;
    }

    NativeFunctionObject* find_function(
        const std::shared_ptr<rolang::Function>& identity) const {
        for (const auto& function : functions)
            if (function->identity == identity) return function.get();
        return nullptr;
    }
};

RuntimeState& runtime_state() {
    static RuntimeState state;
    return state;
}

class CallDepthGuard {
public:
    explicit CallDepthGuard(RuntimeState& state) : state_(state) {
        ++state_.call_depth;
    }
    ~CallDepthGuard() { --state_.call_depth; }

    CallDepthGuard(const CallDepthGuard&) = delete;
    CallDepthGuard& operator=(const CallDepthGuard&) = delete;

private:
    RuntimeState& state_;
};

[[noreturn]] void fail(const std::string& message, int line, int column) {
    std::cerr << "line " << line << ':' << column << ": " << message << '\n';
    std::exit(1);
}

NativeTag tag(const NativeValue& value) {
    return static_cast<NativeTag>(value.tag);
}

NativeFunctionObject* function_object(const NativeValue& value) {
    return reinterpret_cast<NativeFunctionObject*>(
        static_cast<std::uintptr_t>(value.payload));
}

NativeListObject* list_object(const NativeValue& value) {
    return reinterpret_cast<NativeListObject*>(
        static_cast<std::uintptr_t>(value.payload));
}

rolang::Value to_value(const NativeValue& value) {
    switch (tag(value)) {
        case NativeTag::Null:
            return rolang::Value::null();
        case NativeTag::Int64:
            return rolang::Value::int64(static_cast<std::int64_t>(value.payload));
        case NativeTag::Float64: {
            double number = 0;
            static_assert(sizeof(number) == sizeof(value.payload));
            std::memcpy(&number, &value.payload, sizeof(number));
            return rolang::Value::float64(number);
        }
        case NativeTag::Boolean:
            return rolang::Value::boolean(value.payload != 0);
        case NativeTag::String: {
            const auto* string = reinterpret_cast<const std::string*>(
                static_cast<std::uintptr_t>(value.payload));
            if (!string) throw std::runtime_error("invalid native string value");
            return rolang::Value::string(*string);
        }
        case NativeTag::List: {
            NativeListObject* list = list_object(value);
            if (!list || !list->value)
                throw std::runtime_error("list value is invalid");
            return rolang::Value::list(list->value);
        }
        case NativeTag::Function: {
            NativeFunctionObject* function = function_object(value);
            if (!function) throw std::runtime_error("function value is invalid");
            return rolang::Value::function(function->identity);
        }
        case NativeTag::BuiltinPrint:
            return rolang::Value::builtin_print();
        case NativeTag::BuiltinLen:
            return rolang::Value::builtin_len();
        case NativeTag::BuiltinAppend:
            return rolang::Value::builtin_append();
        case NativeTag::Uninitialized:
            throw std::runtime_error("uninitialized native value");
    }
    throw std::runtime_error("invalid native value tag");
}

void from_value(NativeValue* result, const rolang::Value& value) {
    switch (value.type()) {
        case rolang::ValueType::Null:
            result->tag = static_cast<std::uint64_t>(NativeTag::Null);
            result->payload = 0;
            return;
        case rolang::ValueType::Int64:
            result->tag = static_cast<std::uint64_t>(NativeTag::Int64);
            result->payload = static_cast<std::uint64_t>(*value.get_int64());
            return;
        case rolang::ValueType::Float64: {
            result->tag = static_cast<std::uint64_t>(NativeTag::Float64);
            const double number = *value.get_float64();
            std::memcpy(&result->payload, &number, sizeof(number));
            return;
        }
        case rolang::ValueType::Boolean:
            result->tag = static_cast<std::uint64_t>(NativeTag::Boolean);
            result->payload = *value.get_boolean() ? 1 : 0;
            return;
        case rolang::ValueType::String: {
            result->tag = static_cast<std::uint64_t>(NativeTag::String);
            auto* string = runtime_state().own_string(*value.get_string());
            result->payload = reinterpret_cast<std::uintptr_t>(string);
            return;
        }
        case rolang::ValueType::List: {
            result->tag = static_cast<std::uint64_t>(NativeTag::List);
            auto* list = runtime_state().own_list(*value.get_list());
            result->payload = reinterpret_cast<std::uintptr_t>(list);
            return;
        }
        case rolang::ValueType::Function: {
            NativeFunctionObject* function =
                runtime_state().find_function(*value.get_function());
            if (!function)
                throw std::runtime_error(
                    "native operation produced an unknown function");
            result->tag = static_cast<std::uint64_t>(NativeTag::Function);
            result->payload = reinterpret_cast<std::uintptr_t>(function);
            return;
        }
        case rolang::ValueType::BuiltinFunction:
            result->payload = 0;
            switch (value.get_builtin()->kind) {
                case rolang::BuiltinKind::Print:
                    result->tag = static_cast<std::uint64_t>(NativeTag::BuiltinPrint);
                    return;
                case rolang::BuiltinKind::Len:
                    result->tag = static_cast<std::uint64_t>(NativeTag::BuiltinLen);
                    return;
                case rolang::BuiltinKind::Append:
                    result->tag = static_cast<std::uint64_t>(NativeTag::BuiltinAppend);
                    return;
            }
            throw std::runtime_error("native operation produced an unknown builtin");
    }
    throw std::runtime_error("native operation produced an unknown value");
}

template <typename Operation>
void evaluate_at_source(int line, int column, Operation operation) {
    try {
        operation();
    } catch (const std::exception& error) {
        fail(error.what(), line, column);
    }
}

} // namespace

extern "C" void rolang_native_reset() {
    RuntimeState& state = runtime_state();
    if (state.call_depth != 0)
        fail("cannot reset native runtime during a function call", 0, 0);
    state.steps = 0;
}

extern "C" void rolang_native_tick(int line, int column) {
    if (++runtime_state().steps > instruction_limit)
        fail("execution limit exceeded", line, column);
}

extern "C" void rolang_native_enter(const char* name,
                                    std::uint64_t argument_count,
                                    std::uint64_t expected_count,
                                    int call_line, int call_column) {
    if (argument_count != expected_count)
        fail(std::string(name) + "() takes " +
                 std::to_string(expected_count) + " argument(s), got " +
                 std::to_string(argument_count),
             call_line, call_column);
}

extern "C" void rolang_native_load(NativeValue* result,
                                   const NativeValue* local,
                                   const NativeValue* global, const char* name,
                                   int line, int column) {
    if (local && tag(*local) != NativeTag::Uninitialized) {
        *result = *local;
    } else if (global && tag(*global) != NativeTag::Uninitialized) {
        *result = *global;
    } else if (std::strcmp(name, "print") == 0) {
        result->tag = static_cast<std::uint64_t>(NativeTag::BuiltinPrint);
        result->payload = 0;
    } else if (std::strcmp(name, "len") == 0) {
        result->tag = static_cast<std::uint64_t>(NativeTag::BuiltinLen);
        result->payload = 0;
    } else if (std::strcmp(name, "append") == 0) {
        result->tag = static_cast<std::uint64_t>(NativeTag::BuiltinAppend);
        result->payload = 0;
    } else {
        fail("undefined name '" + std::string(name) + "'", line, column);
    }
}

extern "C" void rolang_native_string(NativeValue* result, const char* bytes,
                                     std::uint64_t length) {
    result->tag = static_cast<std::uint64_t>(NativeTag::String);
    auto* string = runtime_state().own_string(
        std::string(bytes, static_cast<std::size_t>(length)));
    result->payload = reinterpret_cast<std::uintptr_t>(string);
}

extern "C" void rolang_native_make_list(NativeValue* result,
                                         const NativeValue* elements,
                                         std::uint64_t count, int line,
                                         int column) {
    evaluate_at_source(line, column, [&] {
        if (count != 0 && !elements)
            throw std::runtime_error("list element storage is invalid");
        if (count > static_cast<std::uint64_t>(
                        std::numeric_limits<std::size_t>::max()))
            throw std::runtime_error("list literal exceeds native size limit");
        std::vector<rolang::Value> values;
        values.reserve(static_cast<std::size_t>(count));
        for (std::uint64_t index = 0; index < count; ++index)
            values.push_back(to_value(elements[index]));
        from_value(result, rolang::Value::list(std::move(values)));
    });
}

extern "C" void rolang_native_index_get(NativeValue* result,
                                        const NativeValue* list,
                                        const NativeValue* index, int line,
                                        int column) {
    evaluate_at_source(line, column, [&] {
        from_value(result, rolang::ValueOperations::list_get(
                               to_value(*list), to_value(*index)));
    });
}

extern "C" void rolang_native_index_set(const NativeValue* list,
                                        const NativeValue* index,
                                        const NativeValue* value, int line,
                                        int column) {
    evaluate_at_source(line, column, [&] {
        rolang::ValueOperations::list_set(
            to_value(*list), to_value(*index), to_value(*value));
    });
}

extern "C" void rolang_native_make_function(NativeValue* result,
                                            NativeFunction function,
                                            const char* name) {
    result->tag = static_cast<std::uint64_t>(NativeTag::Function);
    auto* callable = runtime_state().own_function(function, name);
    result->payload = reinterpret_cast<std::uintptr_t>(callable);
}

extern "C" void rolang_native_unary(NativeValue* result,
                                    const NativeValue* operand,
                                    const char* operation, int line,
                                    int column) {
    evaluate_at_source(line, column, [&] {
        from_value(result, rolang::ValueOperations::unary(
                               operation, to_value(*operand)));
    });
}

extern "C" void rolang_native_binary(NativeValue* result,
                                     const NativeValue* left,
                                     const NativeValue* right,
                                     const char* operation, int line,
                                     int column) {
    evaluate_at_source(line, column, [&] {
        from_value(result, rolang::ValueOperations::binary(
                               operation, to_value(*left), to_value(*right)));
    });
}

extern "C" int rolang_native_truthy(const NativeValue* value, int line,
                                    int column) {
    int result = 0;
    evaluate_at_source(line, column, [&] {
        result = rolang::ValueOperations::truthy(to_value(*value)) ? 1 : 0;
    });
    return result;
}

extern "C" void rolang_native_call(NativeValue* result,
                                   const NativeValue* callee,
                                   const NativeValue* arguments,
                                   std::uint64_t count, int line, int column) {
    if (tag(*callee) == NativeTag::BuiltinPrint) {
        evaluate_at_source(line, column, [&] {
            std::string output;
            for (std::uint64_t index = 0; index < count; ++index) {
                if (index != 0) output += ' ';
                output += rolang::ValueOperations::display(
                    to_value(arguments[index]));
            }
            std::cout << output << '\n';
        });
        result->tag = static_cast<std::uint64_t>(NativeTag::Null);
        result->payload = 0;
        return;
    }
    if (tag(*callee) == NativeTag::BuiltinLen ||
        tag(*callee) == NativeTag::BuiltinAppend) {
        const bool is_len = tag(*callee) == NativeTag::BuiltinLen;
        const std::uint64_t expected = is_len ? 1 : 2;
        if (count != expected)
            fail(std::string(is_len ? "len() takes 1 argument, got "
                                    : "append() takes 2 arguments, got ") +
                     std::to_string(count),
                 line, column);
        evaluate_at_source(line, column, [&] {
            if (is_len) {
                from_value(result, rolang::ValueOperations::list_length(
                                       to_value(arguments[0])));
            } else {
                from_value(result, rolang::ValueOperations::list_append(
                                       to_value(arguments[0]),
                                       to_value(arguments[1])));
            }
        });
        return;
    }
    if (tag(*callee) != NativeTag::Function)
        fail("object is not callable", line, column);
    RuntimeState& state = runtime_state();
    if (state.call_depth >= recursion_limit)
        fail("maximum call depth exceeded", line, column);
    NativeFunctionObject* function = function_object(*callee);
    if (!function || !function->entry)
        fail("function value is invalid", line, column);
    CallDepthGuard call_depth(state);
    function->entry(result, arguments, count, line, column);
}

extern "C" [[noreturn]] void rolang_native_trap(const char* message, int line,
                                                 int column) {
    fail(message, line, column);
}

} // namespace rolang::native
