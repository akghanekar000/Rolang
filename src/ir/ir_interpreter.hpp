#pragma once

#include "ir.hpp"

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace rolang::ir {

struct InterpreterOptions {
    std::size_t instruction_limit = 1'000'000;
    std::size_t recursion_limit = 128;
    bool show_output = true;
};

class Interpreter {
public:
    explicit Interpreter(InterpreterOptions options = {});
    ~Interpreter();

    Interpreter(const Interpreter&) = delete;
    Interpreter& operator=(const Interpreter&) = delete;
    Interpreter(Interpreter&&) noexcept;
    Interpreter& operator=(Interpreter&&) noexcept;

    void run(const Module& module);
    const std::vector<std::string>& output() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace rolang::ir
