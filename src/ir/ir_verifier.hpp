#pragma once

#include "ir.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace rolang::ir {

struct VerificationDiagnostic {
    std::string function;
    FunctionId function_id = 0;
    std::optional<BlockId> block;
    std::optional<std::size_t> instruction;
    std::optional<TemporaryId> value;
    std::string message;
};

std::vector<VerificationDiagnostic> verify(const Module& module);
std::string format_diagnostic(const VerificationDiagnostic& diagnostic);

} // namespace rolang::ir
