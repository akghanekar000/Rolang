#include "backend.hpp"
#include "frontend.hpp"
#include "ir/ir_bytecode_backend.hpp"
#include "ir/ir_interpreter.hpp"
#include "ir/ir_pipeline.hpp"

#include <chrono>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

std::string read_file(const std::string& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("cannot open benchmark source: " + path);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

template <typename Operation>
std::vector<double> measure(std::size_t repetitions, Operation operation) {
    operation();
    std::vector<double> samples;
    samples.reserve(repetitions);
    for (std::size_t index = 0; index < repetitions; ++index) {
        const auto start = Clock::now();
        operation();
        const auto finish = Clock::now();
        samples.push_back(
            std::chrono::duration<double, std::micro>(finish - start).count());
    }
    return samples;
}

void require_output(const std::vector<std::string>& output,
                    const std::string& expected) {
    if (output.size() != 1 || output.front() != expected)
        throw std::runtime_error("benchmark result mismatch");
}

void write_samples(const char* name, const std::vector<double>& samples,
                   bool comma) {
    std::cout << "  \"" << name << "\": [";
    for (std::size_t index = 0; index < samples.size(); ++index) {
        if (index != 0) std::cout << ", ";
        std::cout << samples[index];
    }
    std::cout << ']' << (comma ? "," : "") << '\n';
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 4) {
        std::cerr << "usage: engine_benchmark source.rol expected-output repetitions\n";
        return 2;
    }

    try {
        const std::string source = read_file(argv[1]);
        const std::string expected = argv[2];
        const std::size_t repetitions = std::stoul(argv[3]);
        if (repetitions == 0) throw std::runtime_error("repetitions must be positive");

        const auto parse_samples = measure(repetitions, [&] {
            (void)rolang::parse(rolang::tokenize(source));
        });
        const rolang::Node tree = rolang::parse(rolang::tokenize(source));
        const auto bytecode_compile_samples = measure(repetitions, [&] {
            (void)rolang::compile(tree);
        });
        const rolang::Code bytecode = rolang::compile(tree);

        const auto ir_prepare_samples = measure(repetitions, [&] {
            auto prepared = rolang::ir::prepare_source(
                source, argv[1], false);
            if (!prepared.success()) throw std::runtime_error("IR preparation failed");
        });
        auto prepared = rolang::ir::prepare_source(source, argv[1], false);
        if (!prepared.success()) throw std::runtime_error("IR preparation failed");

        const auto optimized_ir_prepare_samples = measure(repetitions, [&] {
            auto optimized = rolang::ir::prepare_source(
                source, argv[1], true);
            if (!optimized.success())
                throw std::runtime_error("optimized IR preparation failed");
        });
        auto optimized = rolang::ir::prepare_source(source, argv[1], true);
        if (!optimized.success())
            throw std::runtime_error("optimized IR preparation failed");

        const auto lower_samples = measure(repetitions, [&] {
            (void)rolang::ir::lower_to_bytecode(*prepared.module);
        });
        const rolang::Code ir_bytecode =
            rolang::ir::lower_to_bytecode(*prepared.module);

        const auto vm_samples = measure(repetitions, [&] {
            rolang::VM vm(false);
            vm.run(bytecode);
            require_output(vm.output(), expected);
        });
        const auto ir_bytecode_vm_samples = measure(repetitions, [&] {
            rolang::VM vm(false);
            vm.run(ir_bytecode);
            require_output(vm.output(), expected);
        });
        const auto ir_interpreter_samples = measure(repetitions, [&] {
            rolang::ir::Interpreter interpreter(
                rolang::ir::InterpreterOptions{1'000'000, 128, false});
            interpreter.run(*prepared.module);
            require_output(interpreter.output(), expected);
        });

        std::cout << "{\n";
        write_samples("frontend_parse_us", parse_samples, true);
        write_samples("ast_bytecode_compile_us", bytecode_compile_samples, true);
        write_samples("ir_prepare_us", ir_prepare_samples, true);
        write_samples("optimized_ir_prepare_us", optimized_ir_prepare_samples, true);
        write_samples("ir_to_bytecode_us", lower_samples, true);
        write_samples("bytecode_vm_execute_us", vm_samples, true);
        write_samples("ir_bytecode_vm_execute_us", ir_bytecode_vm_samples, true);
        write_samples("direct_ir_execute_us", ir_interpreter_samples, false);
        std::cout << "}\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "engine benchmark failed: " << error.what() << '\n';
        return 1;
    }
}
