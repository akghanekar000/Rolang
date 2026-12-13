#pragma once

#include "ir/ir.hpp"

#include <string>

namespace rolang::native {

struct TargetInfo {
    std::string triple;
    std::string abi;
    std::string compiler;
    std::string assembler;
    std::string linker;
};

TargetInfo detect_target();
std::string emit_assembly(const ir::Module& module);
void build_executable(const ir::Module& module, const std::string& output_path);

} // namespace rolang::native
