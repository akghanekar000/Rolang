#include "ir_bytecode_backend.hpp"

#include "ir_verifier.hpp"

#include <algorithm>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace rolang::ir {
namespace {

using Edge = std::pair<BlockId, BlockId>;

std::string temporary_name(FunctionId function, TemporaryId temporary) {
    return std::string(1, '\x01') + "rolang.ir.tmp." +
           std::to_string(function) + "." + std::to_string(temporary);
}

rolang::Value bytecode_constant(const ConstantValue& constant) {
    return std::visit([](const auto& value) -> rolang::Value {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, std::monostate>)
            return rolang::Value::null();
        else if constexpr (std::is_same_v<T, std::int64_t>)
            return rolang::Value::int64(value);
        else if constexpr (std::is_same_v<T, double>)
            return rolang::Value::float64(value);
        else if constexpr (std::is_same_v<T, bool>)
            return rolang::Value::boolean(value);
        else
            return rolang::Value::string(value);
    }, constant);
}

int bytecode_integer(std::size_t value, const char* description) {
    if (value > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        throw std::runtime_error(std::string("IR bytecode ") + description +
                                 " exceeds the VM bytecode limit");
    return static_cast<int>(value);
}

class FunctionLowerer {
public:
    FunctionLowerer(const Module& module,
                    const std::vector<std::shared_ptr<rolang::Code>>& functions,
                    const Function& function, rolang::Code& code)
        : module_(module), functions_(functions), function_(function), code_(code) {}

    void run() {
        std::map<Edge, std::vector<std::size_t>> edge_patches;
        std::map<BlockId, std::size_t> block_addresses;

        const BasicBlock& entry = block(0);
        const auto first_entry_phi = std::find_if(
            entry.instructions.begin(), entry.instructions.end(),
            [](const Instruction& instruction) {
                return std::holds_alternative<Phi>(instruction.data);
            });
        if (first_entry_phi != entry.instructions.end()) {
            for (auto instruction = entry.instructions.begin();
                 instruction != first_entry_phi; ++instruction)
                lower_instruction(*instruction);
            emit(rolang::Op::Trap, {}, "phi instruction has no predecessor block",
                 0, first_entry_phi->source);
        }

        for (const BasicBlock& block : function_.blocks) {
            block_addresses.emplace(block.id, code_.instructions.size());
            for (const Instruction& instruction : block.instructions)
                lower_instruction(instruction);
            lower_terminator(block, edge_patches);
        }

        std::map<Edge, std::size_t> edge_addresses;
        std::map<Edge, std::size_t> edge_stub_jumps;
        for (const auto& [edge, patch_indices] : edge_patches) {
            (void)patch_indices;
            const BasicBlock& target = block(edge.second);
            const bool has_phi = std::any_of(
                target.instructions.begin(), target.instructions.end(),
                [](const Instruction& instruction) {
                    return std::holds_alternative<Phi>(instruction.data);
                });
            if (!has_phi) continue;

            edge_addresses.emplace(edge, code_.instructions.size());
            lower_phi_edge(edge.first, target);
            emit(rolang::Op::Jump, {}, {}, 0, target.terminator->source, {}, false);
            edge_stub_jumps.emplace(edge, code_.instructions.size() - 1);
        }

        for (const auto& [edge, patch_indices] : edge_patches) {
            const auto stub = edge_addresses.find(edge);
            const std::size_t address = stub == edge_addresses.end()
                                            ? block_addresses.at(edge.second)
                                            : stub->second;
            for (std::size_t patch_index : patch_indices)
                code_.instructions.at(patch_index).target =
                    bytecode_integer(address, "jump target");
        }
        for (const auto& [edge, patch_index] : edge_stub_jumps)
            code_.instructions.at(patch_index).target =
                bytecode_integer(block_addresses.at(edge.second), "jump target");
    }

private:
    const Module& module_;
    const std::vector<std::shared_ptr<rolang::Code>>& functions_;
    const Function& function_;
    rolang::Code& code_;

    const BasicBlock& block(BlockId id) const {
        if (id >= function_.blocks.size() || function_.blocks[id].id != id)
            throw std::runtime_error("IR bytecode lowering encountered invalid block #" +
                                     std::to_string(id));
        return function_.blocks[id];
    }

    void emit(rolang::Op op, rolang::Value value, std::string text, int target,
              SourceLocation source, std::shared_ptr<rolang::Code> nested = {},
              bool counts_toward_limit = true) {
        code_.instructions.push_back(
            {op, std::move(value), std::move(text), target, source.line,
             std::move(nested), source.column, counts_toward_limit});
    }

    void load(Value value, SourceLocation source, bool counts_toward_limit = false) {
        emit(rolang::Op::Load, {}, temporary_name(function_.id, value.id), 0,
             source, {}, counts_toward_limit);
    }

    void store(Value value, SourceLocation source) {
        emit(rolang::Op::Store, {}, temporary_name(function_.id, value.id), 0,
             source, {}, false);
    }

    void lower_instruction(const Instruction& instruction) {
        std::visit([&](const auto& data) {
            using T = std::decay_t<decltype(data)>;
            if constexpr (std::is_same_v<T, Constant>) {
                emit(rolang::Op::Constant, bytecode_constant(data.value), {}, 0,
                     instruction.source);
                store(data.result, instruction.source);
            } else if constexpr (std::is_same_v<T, LoadVariable>) {
                emit(rolang::Op::Load, {}, data.name, 0, instruction.source);
                store(data.result, instruction.source);
            } else if constexpr (std::is_same_v<T, StoreVariable>) {
                load(data.source, instruction.source);
                emit(rolang::Op::Store, {}, data.name, 0, instruction.source, {}, true);
            } else if constexpr (std::is_same_v<T, UnaryOperation>) {
                load(data.operand, instruction.source);
                emit(rolang::Op::Unary, {}, data.op, 0, instruction.source);
                store(data.result, instruction.source);
            } else if constexpr (std::is_same_v<T, BinaryOperation>) {
                load(data.left, instruction.source);
                load(data.right, instruction.source);
                emit(rolang::Op::Binary, {}, data.op, 0, instruction.source);
                store(data.result, instruction.source);
            } else if constexpr (std::is_same_v<T, Call>) {
                if (data.arguments.size() >
                    static_cast<std::size_t>(std::numeric_limits<int>::max()))
                    throw std::runtime_error(
                        "IR bytecode call argument count exceeds the VM limit");
                load(data.callee, instruction.source);
                for (Value argument : data.arguments)
                    load(argument, instruction.source);
                emit(rolang::Op::Call, {}, {},
                     static_cast<int>(data.arguments.size()), instruction.source);
                store(data.result, instruction.source);
            } else if constexpr (std::is_same_v<T, MakeList>) {
                for (Value element : data.elements) load(element, instruction.source);
                emit(rolang::Op::MakeList, {}, {},
                     bytecode_integer(data.elements.size(), "list element count"),
                     instruction.source);
                store(data.result, instruction.source);
            } else if constexpr (std::is_same_v<T, IndexGet>) {
                load(data.list, instruction.source);
                load(data.index, instruction.source);
                emit(rolang::Op::IndexGet, {}, {}, 0, instruction.source);
                store(data.result, instruction.source);
            } else if constexpr (std::is_same_v<T, IndexSet>) {
                load(data.list, instruction.source);
                load(data.index, instruction.source);
                load(data.source, instruction.source);
                emit(rolang::Op::IndexSet, {}, {}, 0, instruction.source);
            } else if constexpr (std::is_same_v<T, MakeFunction>) {
                if (data.function >= functions_.size() ||
                    !functions_[data.function])
                    throw std::runtime_error("IR bytecode lowering encountered invalid "
                                             "function #" +
                                             std::to_string(data.function));
                emit(rolang::Op::MakeFunction, {}, module_.functions[data.function].name,
                     0, instruction.source, functions_[data.function]);
                store(data.result, instruction.source);
            } else if constexpr (std::is_same_v<T, Truthiness>) {
                load(data.operand, instruction.source);
                emit(rolang::Op::ToBool, {}, {}, 0, instruction.source);
                store(data.result, instruction.source);
            } else if constexpr (std::is_same_v<T, Phi>) {
                return;
            }
        }, instruction.data);
    }

    void record_edge(BlockId from, BlockId to, SourceLocation source,
                     std::map<Edge, std::vector<std::size_t>>& patches,
                     rolang::Op opcode, bool counts_toward_limit = true) {
        const std::size_t index = code_.instructions.size();
        emit(opcode, {}, {}, 0, source, {}, counts_toward_limit);
        patches[Edge{from, to}].push_back(index);
    }

    void lower_terminator(const BasicBlock& block,
                          std::map<Edge, std::vector<std::size_t>>& patches) {
        const Terminator& terminator = *block.terminator;
        std::visit([&](const auto& data) {
            using T = std::decay_t<decltype(data)>;
            if constexpr (std::is_same_v<T, Return>) {
                if (data.value) {
                    load(*data.value, terminator.source);
                } else {
                    emit(rolang::Op::Constant, rolang::Value::null(), {}, 0,
                         terminator.source, {}, false);
                }
                emit(rolang::Op::Return, {}, {}, 0, terminator.source);
            } else if constexpr (std::is_same_v<T, Branch>) {
                record_edge(block.id, data.target, terminator.source, patches,
                            rolang::Op::Jump);
            } else if constexpr (std::is_same_v<T, BranchTruthy>) {
                load(data.condition, terminator.source);
                record_edge(block.id, data.if_false, terminator.source, patches,
                            rolang::Op::JumpFalse);
                record_edge(block.id, data.if_true, terminator.source, patches,
                            rolang::Op::Jump, false);
            } else if constexpr (std::is_same_v<T, Unreachable>) {
                emit(rolang::Op::Trap, {}, {}, 0, terminator.source);
            }
        }, terminator.data);
    }

    void lower_phi_edge(BlockId predecessor, const BasicBlock& target) {
        struct Copy {
            Value source;
            Value destination;
            SourceLocation location;
        };
        std::vector<Copy> copies;
        for (const Instruction& instruction : target.instructions) {
            const auto* phi = std::get_if<Phi>(&instruction.data);
            if (!phi) continue;
            const auto incoming = std::find_if(
                phi->incoming.begin(), phi->incoming.end(),
                [predecessor](const auto& value) {
                    return value.first == predecessor;
                });
            if (incoming == phi->incoming.end())
                throw std::runtime_error("IR bytecode lowering found no Phi input for "
                                         "predecessor bb" +
                                         std::to_string(predecessor));
            copies.push_back({incoming->second, phi->result, instruction.source});
        }

        for (const Copy& copy : copies)
            load(copy.source, copy.location, true);
        for (auto copy = copies.rbegin(); copy != copies.rend(); ++copy)
            store(copy->destination, copy->location);
    }
};

} // namespace

rolang::Code lower_to_bytecode(const Module& module) {
    const auto diagnostics = verify(module);
    if (!diagnostics.empty())
        throw std::runtime_error("IR verification failed before bytecode lowering: " +
                                 format_diagnostic(diagnostics.front()));

    std::vector<std::shared_ptr<rolang::Code>> functions(module.functions.size());
    for (const Function& function : module.functions) {
        auto code = std::make_shared<rolang::Code>();
        code->name = function.name;
        code->params = function.parameters;
        code->allow_module_return = function.module_entry;
        functions.at(function.id) = std::move(code);
    }

    for (const Function& function : module.functions)
        FunctionLowerer(module, functions, function, *functions.at(function.id)).run();

    return *functions.at(module.entry);
}

} // namespace rolang::ir
