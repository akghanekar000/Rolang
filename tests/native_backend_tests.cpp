#include "ir/ir_pipeline.hpp"
#include "backend.hpp"
#include "native/native_backend.hpp"
#include "native/native_runtime.hpp"

#include <cstdint>
#include <iostream>
#include <regex>
#include <stdexcept>
#include <string>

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

void test_phi_assignments_are_emitted_on_predecessor_edges() {
    using namespace rolang::ir;
    Function entry;
    entry.id = 0;
    entry.name = "<module>";
    entry.module_entry = true;
    entry.blocks = {
        BasicBlock{
            0,
            {Instruction{Constant{Value{0, ValueType::Boolean}, true}, {1, 1}},
             Instruction{Constant{Value{1, ValueType::Int64}, std::int64_t{10}},
                         {1, 2}},
             Instruction{Constant{Value{4, ValueType::Int64}, std::int64_t{11}},
                         {1, 3}}},
            Terminator{BranchTruthy{Value{0, ValueType::Boolean}, 1, 2}, {1, 1}}},
        BasicBlock{
            1,
            {Instruction{Constant{Value{2, ValueType::Int64}, std::int64_t{20}},
                         {2, 1}},
             Instruction{Constant{Value{5, ValueType::Int64}, std::int64_t{21}},
                         {2, 2}}},
            Terminator{Branch{2}, {2, 2}}},
        BasicBlock{
            2,
            {Instruction{Phi{Value{3, ValueType::Int64},
                             {{0, Value{1, ValueType::Int64}},
                              {1, Value{2, ValueType::Int64}}}},
                         {3, 1}},
             Instruction{Phi{Value{6, ValueType::Int64},
                             {{0, Value{4, ValueType::Int64}},
                              {1, Value{5, ValueType::Int64}}}},
                         {3, 2}}},
            Terminator{Return{Value{3, ValueType::Int64}}, {3, 1}}}};
    Module module{"phi_test.rol", 0, {entry}};

    const std::string assembly = rolang::native::emit_assembly(module);
    require(assembly.find(".Lrolang_fn_0_edge_0_2:") != std::string::npos,
            "assembly is missing the conditional predecessor Phi edge");
    require(assembly.find(".Lrolang_fn_0_edge_1_2:") != std::string::npos,
            "assembly is missing the unconditional predecessor Phi edge");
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
        test_assembly_for_functions_and_branches();
        test_phi_assignments_are_emitted_on_predecessor_edges();
        test_invalid_ir_is_rejected_before_emission();
        std::cout << "native backend tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "native backend test failure: " << error.what() << '\n';
        return 1;
    }
}
