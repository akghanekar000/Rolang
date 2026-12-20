#pragma once

#include "frontend.hpp"
#include "semantic/semantic_types.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace rolang::ir {

using FunctionId = std::uint32_t;
using BlockId = std::uint32_t;
using TemporaryId = std::uint32_t;

enum class ValueType { Dynamic, Int64, Float64, Boolean, String, List, Null, Function };

struct Value {
    TemporaryId id = 0;
    ValueType type = ValueType::Dynamic;
};

using ConstantValue = std::variant<std::monostate, std::int64_t, double, bool, std::string>;

struct Constant {
    Value result;
    ConstantValue value;
};

struct LoadVariable {
    Value result;
    std::string name;
};

struct StoreVariable {
    std::string name;
    Value source;
};

struct UnaryOperation {
    Value result;
    std::string op;
    Value operand;
};

struct BinaryOperation {
    Value result;
    std::string op;
    Value left;
    Value right;
};

struct Call {
    Value result;
    Value callee;
    std::vector<Value> arguments;
};

struct MakeList {
    Value result;
    std::vector<Value> elements;
};

struct IndexGet {
    Value result;
    Value list;
    Value index;
};

struct IndexSet {
    Value list;
    Value index;
    Value source;
};

struct MakeFunction {
    Value result;
    FunctionId function;
};

struct Truthiness {
    Value result;
    Value operand;
};

struct Phi {
    Value result;
    std::vector<std::pair<BlockId, Value>> incoming;
};

using InstructionData = std::variant<Constant, LoadVariable, StoreVariable,
                                     UnaryOperation, BinaryOperation, Call, MakeList,
                                     IndexGet, IndexSet,
                                     MakeFunction, Truthiness, Phi>;

struct SourceLocation {
    int line = 1;
    int column = 1;
};

struct Instruction {
    InstructionData data;
    SourceLocation source;
};

struct Return {
    std::optional<Value> value;
};

struct Branch {
    BlockId target = 0;
};

struct BranchTruthy {
    Value condition;
    BlockId if_true = 0;
    BlockId if_false = 0;
};

struct Unreachable {};

using TerminatorData = std::variant<Return, Branch, BranchTruthy, Unreachable>;

struct Terminator {
    TerminatorData data;
    SourceLocation source;
};

struct BasicBlock {
    BlockId id = 0;
    std::vector<Instruction> instructions;
    std::optional<Terminator> terminator;
};

struct Function {
    FunctionId id = 0;
    std::string name;
    std::vector<std::string> parameters;
    bool module_entry = false;
    std::vector<BasicBlock> blocks;
};

struct Module {
    std::string source_name;
    FunctionId entry = 0;
    std::vector<Function> functions;
};

Module lower(const Node& root, const semantics::AnalysisResult& analysis,
             std::string source_name = "<source>");
std::string format(const Module& module);

} // namespace rolang::ir
