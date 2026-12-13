#pragma once

#include "ir.hpp"

#include "../backend.hpp"

namespace rolang::ir {

rolang::Code lower_to_bytecode(const Module& module);

} // namespace rolang::ir
