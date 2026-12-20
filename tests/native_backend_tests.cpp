#include "ir/ir_pipeline.hpp"
#include "ir/ir_verifier.hpp"
#include "backend.hpp"
#include "native/native_backend.hpp"
#include "native/native_runtime.hpp"

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <regex>
#include <stdexcept>
#include <string>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

void return_first_argument(rolang::native::NativeValue* result,
                           const rolang::native::NativeValue* arguments,
                           std::uint64_t count, int, int) {
    if (count != 1) throw std::runtime_error("unexpected native test arity");
    *result = arguments[0];
}

std::string native_string(const rolang::native::NativeValue& value) {
    require(value.tag ==
                static_cast<std::uint64_t>(rolang::native::NativeTag::String),
            "expected a native string value");
    const auto* string = reinterpret_cast<const std::string*>(
        static_cast<std::uintptr_t>(value.payload));
    require(string != nullptr, "native string payload is null");
    return *string;
}

void test_runtime_owns_copied_strings_and_functions() {
    using namespace rolang::native;
    rolang_native_reset();

    NativeValue original;
    const char initial[] = "start";
    rolang_native_string(&original, initial, sizeof(initial) - 1);
    NativeValue copied = original;

    for (int index = 0; index < 1000; ++index) {
        NativeValue suffix;
        const char byte = 'x';
        rolang_native_string(&suffix, &byte, 1);
        NativeValue concatenated;
        rolang_native_binary(&concatenated, &copied, &suffix, "+", 1, 1);
        copied = concatenated;
    }
    require(native_string(original) == "start",
            "copying or concatenating invalidated an earlier string");
    require(native_string(copied) == "start" + std::string(1000, 'x'),
            "native string concatenation lost data");

    NativeValue function;
    rolang_native_make_function(&function, return_first_argument, "identity");
    NativeValue returned;
    rolang_native_call(&returned, &function, &copied, 1, 1, 1);
    require(native_string(returned) == native_string(copied),
            "native function argument/return lost its string payload");

    rolang_native_reset();
    NativeValue returned_after_reset;
    rolang_native_call(&returned_after_reset, &function, &original, 1, 1, 1);
    require(native_string(returned_after_reset) == "start",
            "runtime reset invalidated a live string or function");
}

void test_runtime_owns_shared_list_values() {
    using namespace rolang::native;
    rolang_native_reset();

    NativeValue empty;
    rolang_native_make_list(&empty, nullptr, 0, 1, 1);
    NativeValue alias = empty;
    NativeValue value{static_cast<std::uint64_t>(NativeTag::Int64), 42};
    NativeValue append{static_cast<std::uint64_t>(NativeTag::BuiltinAppend), 0};
    NativeValue append_arguments[] = {empty, value};
    NativeValue append_result;
    rolang_native_call(&append_result, &append, append_arguments, 2, 1, 1);
    require(append_result.tag == static_cast<std::uint64_t>(NativeTag::Null),
            "native append did not return None");

    NativeValue length{static_cast<std::uint64_t>(NativeTag::BuiltinLen), 0};
    NativeValue length_result;
    rolang_native_call(&length_result, &length, &alias, 1, 1, 1);
    require(length_result.tag == static_cast<std::uint64_t>(NativeTag::Int64) &&
                length_result.payload == 1,
            "native list aliases did not preserve shared mutation");

    NativeValue index{static_cast<std::uint64_t>(NativeTag::Int64), 0};
    NativeValue item;
    rolang_native_index_get(&item, &alias, &index, 1, 1);
    require(item.tag == static_cast<std::uint64_t>(NativeTag::Int64) &&
                item.payload == 42,
            "native list indexing returned the wrong value");

    NativeValue function;
    rolang_native_make_function(&function, return_first_argument, "identity");
    NativeValue function_list;
    rolang_native_make_list(&function_list, &function, 1, 1, 1);
    NativeValue retrieved_function;
    rolang_native_index_get(&retrieved_function, &function_list, &index, 1, 1);
    NativeValue returned;
    rolang_native_call(&returned, &retrieved_function, &value, 1, 1, 1);
    require(returned.tag == value.tag && returned.payload == value.payload,
            "native list did not preserve a function value");

    rolang_native_reset();
    rolang_native_call(&length_result, &length, &alias, 1, 1, 1);
    require(length_result.payload == 1,
            "runtime reset invalidated a copied native list");
}

void test_target_detection() {
    const rolang::native::TargetInfo target = rolang::native::detect_target();
    require(target.triple == "x86_64-linux-gnu",
            "native backend selected an unexpected target");
    require(target.abi == "System V AMD64 ABI",
            "native backend selected an unexpected ABI");
    require(!target.compiler.empty() && !target.assembler.empty() &&
                !target.linker.empty(),
            "native backend did not report its toolchain");
}

void test_assembly_for_functions_and_branches() {
    const auto prepared = rolang::ir::prepare_source(
        "def add(left, right):\n"
        "    return left + right\n"
        "count = 2\n"
        "while count > 0:\n"
        "    if count == 1:\n"
        "        print(add(count, 41))\n"
        "    count = count - 1\n",
        "native_backend_test.rol");
    require(prepared.success(), "native backend test source did not prepare");

    const std::string assembly = rolang::native::emit_assembly(*prepared.module);
    require(assembly.find(".globl main") != std::string::npos,
            "assembly is missing the native entry point");
    require(assembly.find(".Lrolang_fn_") != std::string::npos,
            "assembly is missing generated function labels");
    require(assembly.find("rolang_native_call@PLT") != std::string::npos,
            "assembly is missing native function-call lowering");
    require(assembly.find("rolang_native_binary@PLT") != std::string::npos,
            "assembly is missing scalar-operation lowering");
    require(assembly.find("rolang_vm") == std::string::npos,
            "generated assembly must not call the Rolang VM");
    const std::regex frame_allocation("subq \\$([0-9]+), %rsp");
    bool found_frame = false;
    for (std::sregex_iterator match(assembly.begin(), assembly.end(),
                                    frame_allocation),
         end;
         match != end; ++match) {
        found_frame = true;
        const auto frame_size = std::stoull((*match)[1].str());
        require(frame_size % 16 == 0,
                "native stack frame is not aligned to the System V ABI");
    }
    require(found_frame, "native assembly did not allocate a stack frame");
}

class TemporaryDirectory {
public:
    TemporaryDirectory() {
        std::string pattern =
            (std::filesystem::temp_directory_path() / "rolang-phi-test-XXXXXX")
                .string();
        std::vector<char> writable(pattern.begin(), pattern.end());
        writable.push_back('\0');
        char* result = mkdtemp(writable.data());
        if (!result)
            throw std::runtime_error("cannot create native Phi test directory");
        path_ = result;
    }

    ~TemporaryDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

struct ProcessResult {
    int status;
    std::string output;
};

ProcessResult run_executable(const std::filesystem::path& executable) {
    int output_pipe[2];
    if (pipe(output_pipe) != 0)
        throw std::runtime_error("cannot create native Phi test output pipe");

    const pid_t child = fork();
    if (child < 0) {
        close(output_pipe[0]);
        close(output_pipe[1]);
        throw std::runtime_error("cannot start native Phi test executable");
    }
    if (child == 0) {
        close(output_pipe[0]);
        if (dup2(output_pipe[1], STDOUT_FILENO) < 0) _exit(126);
        close(output_pipe[1]);
        execl(executable.c_str(), executable.c_str(),
              static_cast<char*>(nullptr));
        _exit(127);
    }

    close(output_pipe[1]);
    std::string output;
    char buffer[256];
    while (true) {
        const ssize_t count = read(output_pipe[0], buffer, sizeof(buffer));
        if (count > 0) {
            output.append(buffer, static_cast<std::size_t>(count));
        } else if (count == 0) {
            break;
        } else if (errno != EINTR) {
            close(output_pipe[0]);
            throw std::runtime_error("cannot read native Phi test output");
        }
    }
    close(output_pipe[0]);

    int wait_status = 0;
    while (waitpid(child, &wait_status, 0) < 0) {
        if (errno == EINTR) continue;
        throw std::runtime_error("cannot wait for native Phi test executable");
    }
    const int status = WIFEXITED(wait_status) ? WEXITSTATUS(wait_status) : 128;
    return {status, std::move(output)};
}

rolang::ir::Module make_cross_dependent_phi_module() {
    using namespace rolang::ir;
    Function entry;
    entry.id = 0;
    entry.name = "<module>";
    entry.module_entry = true;
    entry.blocks = {
        BasicBlock{
            0,
            {Instruction{Constant{Value{0, ValueType::Int64}, std::int64_t{0}},
                         {1, 1}},
             Instruction{Constant{Value{1, ValueType::Int64}, std::int64_t{10}},
                         {1, 2}},
             Instruction{Constant{Value{2, ValueType::Int64}, std::int64_t{20}},
                         {1, 3}},
             Instruction{Constant{Value{3, ValueType::Int64}, std::int64_t{1}},
                         {1, 4}},
             Instruction{Constant{Value{4, ValueType::Int64}, std::int64_t{3}},
                         {1, 5}}},
            Terminator{Branch{1}, {1, 6}}},
        BasicBlock{
            1,
            {Instruction{Phi{Value{5, ValueType::Int64},
                             {{0, Value{0, ValueType::Int64}},
                              {2, Value{8, ValueType::Int64}}}},
                         {2, 1}},
             Instruction{Phi{Value{6, ValueType::Int64},
                             {{0, Value{1, ValueType::Int64}},
                              {2, Value{7, ValueType::Int64}}}},
                         {2, 2}},
             Instruction{Phi{Value{7, ValueType::Int64},
                             {{0, Value{2, ValueType::Int64}},
                              {2, Value{6, ValueType::Int64}}}},
                         {2, 3}},
             Instruction{BinaryOperation{Value{9, ValueType::Boolean}, "<",
                                         Value{5, ValueType::Int64},
                                         Value{4, ValueType::Int64}},
                         {2, 4}}},
            Terminator{BranchTruthy{Value{9, ValueType::Boolean}, 2, 3},
                       {2, 5}}},
        BasicBlock{
            2,
            {Instruction{BinaryOperation{Value{8, ValueType::Int64}, "+",
                                         Value{5, ValueType::Int64},
                                         Value{3, ValueType::Int64}},
                         {3, 1}}},
            Terminator{Branch{1}, {3, 2}}},
        BasicBlock{
            3,
            {Instruction{LoadVariable{Value{10, ValueType::Function}, "print"},
                         {4, 1}},
             Instruction{Call{Value{11, ValueType::Null}, Value{10, ValueType::Function},
                               {Value{6, ValueType::Int64}, Value{7, ValueType::Int64}}},
                         {4, 2}}},
            Terminator{Return{std::nullopt}, {4, 3}}}};
    return Module{"cross_dependent_phi_test.rol", 0, {entry}};
}

void test_cross_dependent_phi_copies_execute_correctly() {
    const rolang::ir::Module module = make_cross_dependent_phi_module();
    const auto diagnostics = rolang::ir::verify(module);
    require(diagnostics.empty(),
            diagnostics.empty() ? "" : rolang::ir::format_diagnostic(diagnostics.front()));

    TemporaryDirectory temporary;
    for (const bool optimize : {false, true}) {
        auto prepared = rolang::ir::prepare_module(module, optimize);
        require(prepared.success(),
                prepared.diagnostics.empty()
                    ? "hand-built Phi module did not prepare"
                    : prepared.diagnostics.front());

        const std::filesystem::path executable =
            temporary.path() / (optimize ? "phi-optimized" : "phi-unoptimized");
        rolang::native::build_executable(*prepared.module, executable.string());
        const ProcessResult result = run_executable(executable);
        require(result.status == 0,
                "native Phi executable exited with status " +
                    std::to_string(result.status));
        require(result.output == "20 10\n",
                "cross-dependent Phi values produced '" + result.output +
                    "' instead of '20 10\\n'");
    }
}

void test_list_program_executes_in_native_backend() {
    const std::string source =
        "def identity(value):\n"
        "    return value\n"
        "empty = []\n"
        "numbers = [10, 20, 30]\n"
        "alias = numbers\n"
        "nested = [empty, [True, \"mixed\", None, numbers]]\n"
        "numbers[1] = 99\n"
        "append(alias, 40)\n"
        "returned = identity(numbers)\n"
        "print(empty, len(empty), not empty, not numbers)\n"
        "print(numbers, numbers[1], len(numbers), numbers == alias, "
        "numbers == [10, 99, 30, 40])\n"
        "print(nested, nested[1][3] == returned)\n"
        "print(returned == numbers, append(empty, 7), empty)\n";
    TemporaryDirectory temporary;
    for (const bool optimize : {false, true}) {
        const auto prepared =
            rolang::ir::prepare_source(source, "native_lists_test.rol", optimize);
        require(prepared.success(),
                prepared.diagnostics.empty()
                    ? "native list test source did not prepare"
                    : prepared.diagnostics.front());
        const std::filesystem::path executable =
            temporary.path() /
            (optimize ? "lists-optimized" : "lists-unoptimized");
        rolang::native::build_executable(*prepared.module, executable.string());
        const ProcessResult result = run_executable(executable);
        require(result.status == 0,
                "native list executable exited with status " +
                    std::to_string(result.status) + ": " + result.output);
        require(result.output ==
                    "[] 0 True False\n"
                    "[10, 99, 30, 40] 99 4 True False\n"
                    "[[], [True, \"mixed\", None, [10, 99, 30, 40]]] True\n"
                    "True None [7]\n",
                "native list executable produced unexpected output: " +
                    result.output);
    }
}

void test_invalid_ir_is_rejected_before_emission() {
    auto prepared =
        rolang::ir::prepare_source("print(1)\n", "invalid_ir_test.rol");
    require(prepared.success(), "valid test source did not prepare");
    prepared.module->functions.front().blocks.front().terminator.reset();
    try {
        (void)rolang::native::emit_assembly(*prepared.module);
    } catch (const std::exception& error) {
        require(std::string(error.what()).find("IR verification failed") !=
                    std::string::npos,
                "invalid IR was rejected with an unclear diagnostic");
        return;
    }
    throw std::runtime_error("native backend accepted invalid IR");
}

} // namespace

int main() {
    try {
        test_target_detection();
        test_runtime_owns_copied_strings_and_functions();
        test_runtime_owns_shared_list_values();
        test_assembly_for_functions_and_branches();
        test_cross_dependent_phi_copies_execute_correctly();
        test_list_program_executes_in_native_backend();
        test_invalid_ir_is_rejected_before_emission();
        std::cout << "native backend tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "native backend test failure: " << error.what() << '\n';
        return 1;
    }
}
