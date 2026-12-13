#pragma once

#include "ir.hpp"

#include <optional>
#include <string>
#include <vector>

namespace rolang::ir {

struct PreparationResult {
    std::optional<Module> module;
    std::vector<std::string> diagnostics;

    bool success() const noexcept { return module.has_value(); }
};

PreparationResult prepare_source(const std::string& source,
                                 const std::string& source_name,
                                 bool optimize = false);
PreparationResult prepare_module(Module module, bool optimize = false);

} // namespace rolang::ir
