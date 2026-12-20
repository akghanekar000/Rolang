#include "native_backend.hpp"

#include "native_runtime.hpp"

#include "ir/ir_verifier.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

namespace rolang::native {
namespace {

constexpr char native_runtime_library_name[] =
    "librolang_native_runtime.a";

using ir::BlockId;
using ir::Function;
using ir::FunctionId;
using ir::Module;
using ir::SourceLocation;
using ir::TemporaryId;
using ir::Value;

constexpr std::int64_t max_displacement =
    std::numeric_limits<std::int32_t>::max();

[[noreturn]] void unsupported(const Function& function, BlockId block,
                              SourceLocation source, const std::string& item) {
    throw std::runtime_error(
        "native backend does not support " + item + " in function @" +
        function.name + "#" + std::to_string(function.id) + " bb" +
        std::to_string(block) + " at " + std::to_string(source.line) + ":" +
        std::to_string(source.column));
}

std::string quote_bytes(const std::string& bytes) {
    std::ostringstream out;
    out << ".byte ";
    for (std::size_t index = 0; index <= bytes.size(); ++index) {
        if (index != 0) out << ',';
        const unsigned int byte =
            index == bytes.size()
                ? 0
                : static_cast<unsigned char>(bytes[index]);
        out << "0x" << std::hex << std::setw(2) << std::setfill('0') << byte;
    }
    return out.str();
}

class StringPool {
public:
    std::string add(std::string value) {
        const auto found = labels_.find(value);
        if (found != labels_.end()) return found->second;
        const std::string label = ".Lrolang_string_" +
                                  std::to_string(entries_.size());
        labels_.emplace(value, label);
        entries_.emplace_back(label, std::move(value));
        return label;
    }

    void emit(std::ostream& out) const {
        if (entries_.empty()) return;
        out << "\n.section .rodata\n";
        for (const auto& [label, value] : entries_)
            out << label << ":\n\t" << quote_bytes(value) << '\n';
    }

private:
    std::map<std::string, std::string> labels_;
    std::vector<std::pair<std::string, std::string>> entries_;
};

struct FrameLayout {
    std::map<TemporaryId, std::int64_t> temporaries;
    std::map<std::string, std::int64_t> locals;
    std::map<std::pair<BlockId, BlockId>, std::vector<std::int64_t>> phi_staging;
    std::map<std::size_t, std::vector<std::int64_t>> call_arguments;
    std::map<std::pair<BlockId, std::size_t>, std::vector<std::int64_t>>
        list_elements;
    std::int64_t out_pointer = 0;
    std::int64_t args_pointer = 0;
    std::int64_t argument_count = 0;
    std::int64_t call_line = 0;
    std::int64_t call_column = 0;
    std::size_t frame_size = 0;
};

class ModuleEmitter;

class FunctionEmitter {
public:
    FunctionEmitter(const Module& module, const Function& function,
                    const std::map<std::string, std::size_t>& globals,
                    StringPool& strings)
        : module_(module), function_(function), globals_(globals),
          strings_(strings) {
        build_layout();
    }

    void emit(std::ostream& out) {
        out << "\n.type " << function_label(function_.id) << ",@function\n"
            << function_label(function_.id) << ":\n"
            << "\tpushq %rbp\n"
            << "\tmovq %rsp, %rbp\n";
        if (layout_.frame_size != 0)
            out << "\tsubq $" << layout_.frame_size << ", %rsp\n";
        emit_prologue(out);
        for (const ir::BasicBlock& block : function_.blocks) {
            out << block_label(function_.id, block.id) << ":\n";
            for (std::size_t index = 0; index < block.instructions.size(); ++index) {
                const ir::Instruction& instruction = block.instructions[index];
                if (std::holds_alternative<ir::Phi>(instruction.data)) continue;
                emit_tick(out, instruction.source);
                emit_instruction(out, block, index, instruction);
            }
            emit_tick(out, block.terminator->source);
            emit_terminator(out, block);
        }
        emit_phi_edges(out);
        out << "\t.size " << function_label(function_.id) << ", .-"
            << function_label(function_.id) << '\n';
    }

private:
    const Module& module_;
    const Function& function_;
    const std::map<std::string, std::size_t>& globals_;
    StringPool& strings_;
    FrameLayout layout_;
    std::map<std::pair<BlockId, BlockId>, std::string> phi_edge_labels_;
    std::vector<std::pair<std::size_t, const ir::Call*>> calls_;

    static std::string function_label(FunctionId id) {
        return ".Lrolang_fn_" + std::to_string(id);
    }

    static std::string block_label(FunctionId function, BlockId block) {
        return ".Lrolang_fn_" + std::to_string(function) + "_bb_" +
               std::to_string(block);
    }

    static std::string edge_label(FunctionId function, BlockId from, BlockId to) {
        return ".Lrolang_fn_" + std::to_string(function) + "_edge_" +
               std::to_string(from) + "_" + std::to_string(to);
    }

    std::int64_t allocate_slot(std::size_t& count) {
        if (count >= static_cast<std::size_t>(max_displacement / 16))
            throw std::runtime_error("native function frame exceeds x86-64 limit");
        ++count;
        return -static_cast<std::int64_t>(count * 16);
    }

    static std::int64_t payload_offset(std::int64_t slot) { return slot + 8; }

    void add_value(Value value, std::set<TemporaryId>& values) {
        values.insert(value.id);
    }

    void build_layout() {
        std::set<TemporaryId> values;
        std::set<std::string> local_names(function_.parameters.begin(),
                                          function_.parameters.end());
        std::set<std::pair<BlockId, BlockId>> phi_edges;
        std::size_t call_index = 0;

        for (const ir::BasicBlock& block : function_.blocks) {
            for (const ir::Instruction& instruction : block.instructions) {
                if (!function_.module_entry) {
                    if (const auto* store =
                            std::get_if<ir::StoreVariable>(&instruction.data))
                        local_names.insert(store->name);
                }
            }
        }

        for (const ir::BasicBlock& block : function_.blocks) {
            bool non_phi_seen = false;
            for (std::size_t index = 0; index < block.instructions.size(); ++index) {
                const ir::Instruction& instruction = block.instructions[index];
                if (std::holds_alternative<ir::Phi>(instruction.data)) {
                    if (non_phi_seen || block.id == 0)
                        unsupported(function_, block.id, instruction.source,
                                    "Phi outside a leading non-entry block sequence");
                } else {
                    non_phi_seen = true;
                }
                std::visit([&](const auto& data) {
                    using T = std::decay_t<decltype(data)>;
                    if constexpr (!std::is_same_v<T, ir::StoreVariable> &&
                                  !std::is_same_v<T, ir::IndexSet>)
                        add_value(data.result, values);
                    if constexpr (std::is_same_v<T, ir::LoadVariable>) {
                        (void)data;
                    } else if constexpr (std::is_same_v<T, ir::StoreVariable>) {
                        if (!function_.module_entry) local_names.insert(data.name);
                        add_value(data.source, values);
                    } else if constexpr (std::is_same_v<T, ir::UnaryOperation> ||
                                         std::is_same_v<T, ir::Truthiness>) {
                        add_value(data.operand, values);
                    } else if constexpr (std::is_same_v<T, ir::BinaryOperation>) {
                        add_value(data.left, values);
                        add_value(data.right, values);
                    } else if constexpr (std::is_same_v<T, ir::Call>) {
                        add_value(data.callee, values);
                        for (Value argument : data.arguments)
                            add_value(argument, values);
                        calls_.emplace_back(call_index++, &data);
                    } else if constexpr (std::is_same_v<T, ir::MakeList>) {
                        for (Value element : data.elements) add_value(element, values);
                    } else if constexpr (std::is_same_v<T, ir::IndexGet>) {
                        add_value(data.list, values);
                        add_value(data.index, values);
                    } else if constexpr (std::is_same_v<T, ir::IndexSet>) {
                        add_value(data.list, values);
                        add_value(data.index, values);
                        add_value(data.source, values);
                    } else if constexpr (std::is_same_v<T, ir::Phi>) {
                        for (const auto& [predecessor, incoming] : data.incoming) {
                            add_value(incoming, values);
                            phi_edges.emplace(predecessor, block.id);
                        }
                    }
                }, instruction.data);
            }
            std::visit([&](const auto& terminator) {
                using T = std::decay_t<decltype(terminator)>;
                if constexpr (std::is_same_v<T, ir::Return>) {
                    if (terminator.value) add_value(*terminator.value, values);
                } else if constexpr (std::is_same_v<T, ir::BranchTruthy>) {
                    add_value(terminator.condition, values);
                }
            }, block.terminator->data);
        }

        std::size_t slot_count = 0;
        layout_.out_pointer = allocate_slot(slot_count);
        layout_.args_pointer = allocate_slot(slot_count);
        layout_.argument_count = allocate_slot(slot_count);
        layout_.call_line = allocate_slot(slot_count);
        layout_.call_column = allocate_slot(slot_count);
        for (TemporaryId value : values)
            layout_.temporaries.emplace(value, allocate_slot(slot_count));
        for (const std::string& name : local_names)
            layout_.locals.emplace(name, allocate_slot(slot_count));

        for (const auto& [from, to] : phi_edges) {
            std::vector<std::int64_t>& staging =
                layout_.phi_staging[{from, to}];
            const ir::BasicBlock& target = function_.blocks.at(to);
            for (const ir::Instruction& instruction : target.instructions) {
                const auto* phi = std::get_if<ir::Phi>(&instruction.data);
                if (!phi) break;
                staging.push_back(allocate_slot(slot_count));
            }
            phi_edge_labels_.emplace(
                std::make_pair(from, to), edge_label(function_.id, from, to));
        }

        for (const auto& [index, call] : calls_) {
            std::vector<std::int64_t>& slots = layout_.call_arguments[index];
            slots.resize(call->arguments.size());
            for (std::size_t argument = call->arguments.size(); argument > 0;
                 --argument)
                slots[argument - 1] = allocate_slot(slot_count);
        }
        for (const ir::BasicBlock& block : function_.blocks) {
            for (std::size_t index = 0; index < block.instructions.size(); ++index) {
                const auto* list =
                    std::get_if<ir::MakeList>(&block.instructions[index].data);
                if (!list) continue;
                std::vector<std::int64_t>& slots =
                    layout_.list_elements[{block.id, index}];
                slots.resize(list->elements.size());
                for (std::size_t element = list->elements.size(); element > 0;
                     --element)
                    slots[element - 1] = allocate_slot(slot_count);
            }
        }
        if (slot_count > static_cast<std::size_t>(max_displacement / 16))
            throw std::runtime_error("native function frame exceeds x86-64 limit");
        layout_.frame_size = ((slot_count * 16 + 15) / 16) * 16;
    }

    std::int64_t temporary(Value value) const {
        return layout_.temporaries.at(value.id);
    }

    void emit_tick(std::ostream& out, SourceLocation source) {
        out << "\tmovl $" << source.line << ", %edi\n"
            << "\tmovl $" << source.column << ", %esi\n"
            << "\tcall rolang_native_tick@PLT\n";
    }

    void emit_copy(std::ostream& out, std::int64_t source,
                   std::int64_t destination) {
        out << "\tmovq " << source << "(%rbp), %rax\n"
            << "\tmovq %rax, " << destination << "(%rbp)\n"
            << "\tmovq " << payload_offset(source) << "(%rbp), %rax\n"
            << "\tmovq %rax, " << payload_offset(destination) << "(%rbp)\n";
    }

    void emit_return_copy(std::ostream& out, std::int64_t source) {
        out << "\tmovq " << layout_.out_pointer << "(%rbp), %rdi\n"
            << "\tmovq " << source << "(%rbp), %rax\n"
            << "\tmovq %rax, (%rdi)\n"
            << "\tmovq " << payload_offset(source) << "(%rbp), %rax\n"
            << "\tmovq %rax, 8(%rdi)\n";
    }

    void emit_epilogue(std::ostream& out) {
        out << "\tleave\n\tret\n";
    }

    void emit_prologue(std::ostream& out) {
        out << "\tmovq %rdi, " << layout_.out_pointer << "(%rbp)\n"
            << "\tmovq %rsi, " << layout_.args_pointer << "(%rbp)\n"
            << "\tmovq %rdx, " << layout_.argument_count << "(%rbp)\n"
            << "\tmovq %rcx, " << layout_.call_line << "(%rbp)\n"
            << "\tmovq %r8, " << layout_.call_column << "(%rbp)\n"
            << "\tleaq " << strings_.add(function_.name) << "(%rip), %rdi\n"
            << "\tmovq " << layout_.argument_count << "(%rbp), %rsi\n"
            << "\tmovq $" << function_.parameters.size() << ", %rdx\n"
            << "\tmovl " << layout_.call_line << "(%rbp), %ecx\n"
            << "\tmovl " << layout_.call_column << "(%rbp), %r8d\n"
            << "\tcall rolang_native_enter@PLT\n";
        for (std::size_t index = 0; index < function_.parameters.size(); ++index) {
            const std::int64_t destination =
                layout_.locals.at(function_.parameters[index]);
            out << "\tmovq " << layout_.args_pointer << "(%rbp), %rax\n"
                << "\tmovq " << index * 16 << "(%rax), %rcx\n"
                << "\tmovq %rcx, " << destination << "(%rbp)\n"
                << "\tmovq " << index * 16 + 8 << "(%rax), %rcx\n"
                << "\tmovq %rcx, " << payload_offset(destination)
                << "(%rbp)\n";
        }
    }

    void emit_variable_load(std::ostream& out, const ir::LoadVariable& load,
                            SourceLocation source) {
        const auto local = layout_.locals.find(load.name);
        const auto global = globals_.find(load.name);
        if (function_.module_entry && global != globals_.end()) {
            emit_global_load(out, load, source, global->second, false);
        } else if (local != layout_.locals.end()) {
            emit_global_load(out, load, source, global == globals_.end()
                                                   ? std::numeric_limits<std::size_t>::max()
                                                   : global->second,
                             true);
        } else if (global != globals_.end()) {
            emit_global_load(out, load, source, global->second, false);
        } else if (load.name == "print") {
            out << "\tmovq $" << static_cast<std::uint64_t>(NativeTag::BuiltinPrint)
                << ", " << temporary(load.result) << "(%rbp)\n"
                << "\tmovq $0, " << payload_offset(temporary(load.result))
                << "(%rbp)\n";
        } else {
            emit_global_load(out, load, source,
                             std::numeric_limits<std::size_t>::max(), false);
        }
    }

    void emit_global_load(std::ostream& out, const ir::LoadVariable& load,
                          SourceLocation source, std::size_t global, bool has_local) {
        const std::string name_label = strings_.add(load.name);
        out << "\tleaq " << temporary(load.result) << "(%rbp), %rdi\n";
        if (has_local)
            out << "\tleaq " << layout_.locals.at(load.name) << "(%rbp), %rsi\n";
        else
            out << "\txorl %esi, %esi\n";
        if (global == std::numeric_limits<std::size_t>::max())
            out << "\txorl %edx, %edx\n";
        else
            out << "\tleaq .Lrolang_global_" << global << "(%rip), %rdx\n";
        out << "\tleaq " << name_label << "(%rip), %rcx\n"
            << "\tmovl $" << source.line << ", %r8d\n"
            << "\tmovl $" << source.column << ", %r9d\n"
            << "\tcall rolang_native_load@PLT\n";
    }

    void emit_instruction(std::ostream& out, const ir::BasicBlock& block,
                          std::size_t index, const ir::Instruction& instruction) {
        std::visit([&](const auto& data) {
            using T = std::decay_t<decltype(data)>;
            if constexpr (std::is_same_v<T, ir::Constant>) {
                emit_constant(out, data, instruction.source);
            } else if constexpr (std::is_same_v<T, ir::LoadVariable>) {
                emit_variable_load(out, data, instruction.source);
            } else if constexpr (std::is_same_v<T, ir::StoreVariable>) {
                if (function_.module_entry) {
                    const auto found = globals_.find(data.name);
                    if (found == globals_.end())
                        unsupported(function_, block.id, instruction.source,
                                    "module variable store");
                    emit_global_store(out, temporary(data.source), found->second);
                } else {
                    emit_copy(out, temporary(data.source),
                              layout_.locals.at(data.name));
                }
            } else if constexpr (std::is_same_v<T, ir::UnaryOperation>) {
                emit_unary(out, data, instruction.source);
            } else if constexpr (std::is_same_v<T, ir::BinaryOperation>) {
                emit_binary(out, data, instruction.source);
            } else if constexpr (std::is_same_v<T, ir::Call>) {
                emit_call(out, data, instruction.source, call_index_for(block.id, index));
            } else if constexpr (std::is_same_v<T, ir::MakeList>) {
                emit_make_list(out, data, instruction.source, block.id, index);
            } else if constexpr (std::is_same_v<T, ir::IndexGet>) {
                emit_index_get(out, data, instruction.source);
            } else if constexpr (std::is_same_v<T, ir::IndexSet>) {
                emit_index_set(out, data, instruction.source);
            } else if constexpr (std::is_same_v<T, ir::MakeFunction>) {
                emit_make_function(out, data, instruction.source);
            } else if constexpr (std::is_same_v<T, ir::Truthiness>) {
                emit_truthiness(out, data, instruction.source);
            } else if constexpr (std::is_same_v<T, ir::Phi>) {
                return;
            }
        }, instruction.data);
    }

    std::size_t call_index_for(BlockId block, std::size_t instruction) const {
        std::size_t index = 0;
        for (const ir::BasicBlock& candidate : function_.blocks) {
            for (std::size_t current = 0; current < candidate.instructions.size(); ++current) {
                if (!std::holds_alternative<ir::Call>(candidate.instructions[current].data))
                    continue;
                if (candidate.id == block && current == instruction) return index;
                ++index;
            }
        }
        throw std::logic_error("native call staging area is missing");
    }

    void emit_constant(std::ostream& out, const ir::Constant& constant,
                       SourceLocation source) {
        const std::int64_t slot = temporary(constant.result);
        std::visit([&](const auto& value) {
            using T = std::decay_t<decltype(value)>;
            NativeTag tag = NativeTag::Null;
            std::uint64_t payload = 0;
            if constexpr (std::is_same_v<T, std::int64_t>) {
                tag = NativeTag::Int64;
                payload = static_cast<std::uint64_t>(value);
            } else if constexpr (std::is_same_v<T, double>) {
                tag = NativeTag::Float64;
                std::memcpy(&payload, &value, sizeof(payload));
            } else if constexpr (std::is_same_v<T, bool>) {
                tag = NativeTag::Boolean;
                payload = value ? 1 : 0;
            } else if constexpr (std::is_same_v<T, std::string>) {
                const std::string label = strings_.add(value);
                out << "\tleaq " << slot << "(%rbp), %rdi\n"
                    << "\tleaq " << label << "(%rip), %rsi\n"
                    << "\tmovq $" << value.size() << ", %rdx\n"
                    << "\tcall rolang_native_string@PLT\n";
                return;
            }
            out << "\tmovq $" << static_cast<std::uint64_t>(tag) << ", "
                << slot << "(%rbp)\n"
                << "\tmovabsq $" << payload << ", %rax\n"
                << "\tmovq %rax, " << payload_offset(slot) << "(%rbp)\n";
        }, constant.value);
        (void)source;
    }

    void emit_unary(std::ostream& out, const ir::UnaryOperation& operation,
                    SourceLocation source) {
        out << "\tleaq " << temporary(operation.result) << "(%rbp), %rdi\n"
            << "\tleaq " << temporary(operation.operand) << "(%rbp), %rsi\n"
            << "\tleaq " << strings_.add(operation.op) << "(%rip), %rdx\n"
            << "\tmovl $" << source.line << ", %ecx\n"
            << "\tmovl $" << source.column << ", %r8d\n"
            << "\tcall rolang_native_unary@PLT\n";
    }

    void emit_binary(std::ostream& out, const ir::BinaryOperation& operation,
                     SourceLocation source) {
        out << "\tleaq " << temporary(operation.result) << "(%rbp), %rdi\n"
            << "\tleaq " << temporary(operation.left) << "(%rbp), %rsi\n"
            << "\tleaq " << temporary(operation.right) << "(%rbp), %rdx\n"
            << "\tleaq " << strings_.add(operation.op) << "(%rip), %rcx\n"
            << "\tmovl $" << source.line << ", %r8d\n"
            << "\tmovl $" << source.column << ", %r9d\n"
            << "\tcall rolang_native_binary@PLT\n";
    }

    void emit_truthiness(std::ostream& out, const ir::Truthiness& operation,
                         SourceLocation source) {
        out << "\tleaq " << temporary(operation.operand) << "(%rbp), %rdi\n"
            << "\tmovl $" << source.line << ", %esi\n"
            << "\tmovl $" << source.column << ", %edx\n"
            << "\tcall rolang_native_truthy@PLT\n"
            << "\tmovq $" << static_cast<std::uint64_t>(NativeTag::Boolean)
            << ", " << temporary(operation.result) << "(%rbp)\n"
            << "\tmovq %rax, " << payload_offset(temporary(operation.result))
            << "(%rbp)\n";
    }

    void emit_make_function(std::ostream& out, const ir::MakeFunction& operation,
                            SourceLocation) {
        out << "\tleaq " << temporary(operation.result) << "(%rbp), %rdi\n"
            << "\tleaq " << function_label(operation.function) << "(%rip), %rsi\n"
            << "\tleaq "
            << strings_.add(module_.functions.at(operation.function).name)
            << "(%rip), %rdx\n"
            << "\tcall rolang_native_make_function@PLT\n";
    }

    void emit_call(std::ostream& out, const ir::Call& call,
                   SourceLocation source, std::size_t call_index) {
        const std::vector<std::int64_t>& argument_slots =
            layout_.call_arguments.at(call_index);
        for (std::size_t index = 0; index < call.arguments.size(); ++index)
            emit_copy(out, temporary(call.arguments[index]), argument_slots[index]);
        out << "\tleaq " << temporary(call.result) << "(%rbp), %rdi\n"
            << "\tleaq " << temporary(call.callee) << "(%rbp), %rsi\n";
        if (argument_slots.empty())
            out << "\txorl %edx, %edx\n";
        else
            out << "\tleaq " << argument_slots.front() << "(%rbp), %rdx\n";
        out << "\tmovq $" << call.arguments.size() << ", %rcx\n"
            << "\tmovl $" << source.line << ", %r8d\n"
            << "\tmovl $" << source.column << ", %r9d\n"
            << "\tcall rolang_native_call@PLT\n";
    }

    void emit_make_list(std::ostream& out, const ir::MakeList& list,
                        SourceLocation source, BlockId block,
                        std::size_t instruction) {
        const auto& elements =
            layout_.list_elements.at({block, instruction});
        for (std::size_t index = 0; index < list.elements.size(); ++index)
            emit_copy(out, temporary(list.elements[index]), elements[index]);
        out << "\tleaq " << temporary(list.result) << "(%rbp), %rdi\n";
        if (elements.empty())
            out << "\txorl %esi, %esi\n";
        else
            out << "\tleaq " << elements.front() << "(%rbp), %rsi\n";
        out << "\tmovq $" << list.elements.size() << ", %rdx\n"
            << "\tmovl $" << source.line << ", %ecx\n"
            << "\tmovl $" << source.column << ", %r8d\n"
            << "\tcall rolang_native_make_list@PLT\n";
    }

    void emit_index_get(std::ostream& out, const ir::IndexGet& operation,
                        SourceLocation source) {
        out << "\tleaq " << temporary(operation.result) << "(%rbp), %rdi\n"
            << "\tleaq " << temporary(operation.list) << "(%rbp), %rsi\n"
            << "\tleaq " << temporary(operation.index) << "(%rbp), %rdx\n"
            << "\tmovl $" << source.line << ", %ecx\n"
            << "\tmovl $" << source.column << ", %r8d\n"
            << "\tcall rolang_native_index_get@PLT\n";
    }

    void emit_index_set(std::ostream& out, const ir::IndexSet& operation,
                        SourceLocation source) {
        out << "\tleaq " << temporary(operation.list) << "(%rbp), %rdi\n"
            << "\tleaq " << temporary(operation.index) << "(%rbp), %rsi\n"
            << "\tleaq " << temporary(operation.source) << "(%rbp), %rdx\n"
            << "\tmovl $" << source.line << ", %ecx\n"
            << "\tmovl $" << source.column << ", %r8d\n"
            << "\tcall rolang_native_index_set@PLT\n";
    }

    void emit_global_store(std::ostream& out, std::int64_t source,
                           std::size_t global) {
        out << "\tmovq " << source << "(%rbp), %rax\n"
            << "\tmovq %rax, .Lrolang_global_" << global << "(%rip)\n"
            << "\tmovq " << payload_offset(source) << "(%rbp), %rax\n"
            << "\tmovq %rax, .Lrolang_global_" << global
            << "+8(%rip)\n";
    }

    std::string edge_for(BlockId from, BlockId to) const {
        const auto found = phi_edge_labels_.find({from, to});
        return found == phi_edge_labels_.end()
                   ? block_label(function_.id, to)
                   : found->second;
    }

    void emit_terminator(std::ostream& out, const ir::BasicBlock& block) {
        const ir::Terminator& terminator = *block.terminator;
        std::visit([&](const auto& data) {
            using T = std::decay_t<decltype(data)>;
            if constexpr (std::is_same_v<T, ir::Return>) {
                if (data.value) {
                    emit_return_copy(out, temporary(*data.value));
                } else {
                    out << "\tmovq "
                        << layout_.out_pointer << "(%rbp), %rax\n"
                        << "\tmovq $"
                        << static_cast<std::uint64_t>(NativeTag::Null)
                        << ", (%rax)\n\tmovq $0, 8(%rax)\n";
                }
                emit_epilogue(out);
            } else if constexpr (std::is_same_v<T, ir::Branch>) {
                out << "\tjmp " << edge_for(block.id, data.target) << '\n';
            } else if constexpr (std::is_same_v<T, ir::BranchTruthy>) {
                out << "\tleaq " << temporary(data.condition) << "(%rbp), %rdi\n"
                    << "\tmovl $" << terminator.source.line << ", %esi\n"
                    << "\tmovl $" << terminator.source.column << ", %edx\n"
                    << "\tcall rolang_native_truthy@PLT\n"
                    << "\ttestl %eax, %eax\n"
                    << "\tjne " << edge_for(block.id, data.if_true) << '\n'
                    << "\tjmp " << edge_for(block.id, data.if_false) << '\n';
            } else if constexpr (std::is_same_v<T, ir::Unreachable>) {
                out << "\tleaq " << strings_.add("entered unreachable IR block")
                    << "(%rip), %rdi\n"
                    << "\tmovl $" << terminator.source.line << ", %esi\n"
                    << "\tmovl $" << terminator.source.column << ", %edx\n"
                    << "\tcall rolang_native_trap@PLT\n\tud2\n";
            }
        }, terminator.data);
    }

    void emit_phi_edges(std::ostream& out) {
        for (const auto& [edge, label] : phi_edge_labels_) {
            const ir::BasicBlock& target = function_.blocks.at(edge.second);
            const auto& staging = layout_.phi_staging.at(edge);
            out << label << ":\n";
            std::size_t phi_index = 0;
            for (const ir::Instruction& instruction : target.instructions) {
                const auto* phi = std::get_if<ir::Phi>(&instruction.data);
                if (!phi) break;
                emit_tick(out, instruction.source);
                const auto incoming = std::find_if(
                    phi->incoming.begin(), phi->incoming.end(),
                    [&](const auto& candidate) {
                        return candidate.first == edge.first;
                    });
                if (incoming == phi->incoming.end())
                    unsupported(function_, target.id, instruction.source,
                                "Phi input missing for predecessor");
                emit_copy(out, temporary(incoming->second), staging[phi_index++]);
            }
            phi_index = 0;
            for (const ir::Instruction& instruction : target.instructions) {
                const auto* phi = std::get_if<ir::Phi>(&instruction.data);
                if (!phi) break;
                emit_copy(out, staging[phi_index++], temporary(phi->result));
            }
            out << "\tjmp " << block_label(function_.id, edge.second) << '\n';
        }
    }
};

void collect_globals(const Module& module,
                    std::map<std::string, std::size_t>& globals) {
    const ir::Function& entry = module.functions.at(module.entry);
    for (const ir::BasicBlock& block : entry.blocks)
        for (const ir::Instruction& instruction : block.instructions)
            if (const auto* store =
                    std::get_if<ir::StoreVariable>(&instruction.data))
                globals.emplace(store->name, globals.size());
}

std::string emit_module_assembly(const Module& module) {
    const auto diagnostics = ir::verify(module);
    if (!diagnostics.empty())
        throw std::runtime_error("IR verification failed before native lowering: " +
                                 ir::format_diagnostic(diagnostics.front()));

    std::map<std::string, std::size_t> globals;
    collect_globals(module, globals);
    StringPool strings;
    std::ostringstream out;
    out << ".text\n"
        << ".globl main\n.type main,@function\nmain:\n"
        << "\tpushq %rbp\n\tmovq %rsp, %rbp\n\tsubq $16, %rsp\n"
        << "\tcall rolang_native_reset@PLT\n"
        << "\tleaq -16(%rbp), %rdi\n"
        << "\txorl %esi, %esi\n\txorl %edx, %edx\n"
        << "\tmovl $1, %ecx\n\tmovl $1, %r8d\n"
        << "\tcall .Lrolang_fn_" << module.entry << '\n'
        << "\txorl %eax, %eax\n\tleave\n\tret\n"
        << ".size main, .-main\n";

    for (const Function& function : module.functions)
        FunctionEmitter(module, function, globals, strings).emit(out);

    if (!globals.empty()) {
        out << "\n.bss\n";
        for (const auto& [name, index] : globals) {
            (void)name;
            out << "\t.p2align 4\n.Lrolang_global_" << index
                << ":\n\t.zero 16\n";
        }
    }
    strings.emit(out);
    out << "\n.section .note.GNU-stack,\"\",@progbits\n";
    return out.str();
}

int wait_for(pid_t child) {
    int status = 0;
    while (waitpid(child, &status, 0) < 0) {
        if (errno == EINTR) continue;
        throw std::runtime_error("failed waiting for native toolchain process");
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return 128;
}

int run_process(const std::vector<std::string>& arguments, bool quiet) {
    if (arguments.empty()) throw std::logic_error("empty native toolchain command");
    const pid_t child = fork();
    if (child < 0) throw std::runtime_error("failed to start native toolchain");
    if (child == 0) {
        if (quiet) {
            const int null_file = open("/dev/null", O_WRONLY);
            if (null_file >= 0) {
                dup2(null_file, STDOUT_FILENO);
                dup2(null_file, STDERR_FILENO);
                close(null_file);
            }
        }
        std::vector<char*> argv;
        argv.reserve(arguments.size() + 1);
        for (const std::string& argument : arguments)
            argv.push_back(const_cast<char*>(argument.c_str()));
        argv.push_back(nullptr);
        execvp(argv.front(), argv.data());
        _exit(errno == ENOENT ? 127 : 126);
    }
    return wait_for(child);
}

class TemporaryDirectory {
public:
    explicit TemporaryDirectory(const std::filesystem::path& parent) {
        std::string pattern = (parent / ".rolang-native-XXXXXX").string();
        std::vector<char> writable(pattern.begin(), pattern.end());
        writable.push_back('\0');
        char* result = mkdtemp(writable.data());
        if (!result)
            throw std::runtime_error("cannot create native build directory: " +
                                     std::string(std::strerror(errno)));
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

void write_file(const std::filesystem::path& path, const std::string& content) {
    std::ofstream output(path, std::ios::binary);
    if (!output) throw std::runtime_error("cannot write native assembly file");
    output << content;
    if (!output) throw std::runtime_error("failed writing native assembly file");
}

std::filesystem::path runtime_library_path() {
    std::error_code error;
    const std::filesystem::path executable =
        std::filesystem::read_symlink("/proc/self/exe", error);
    if (error || executable.empty())
        throw std::runtime_error(
            "cannot locate running compiler executable for native runtime support");

    const std::filesystem::path library =
        executable.parent_path() / native_runtime_library_name;
    if (!std::filesystem::is_regular_file(library, error) || error)
        throw std::runtime_error(
            "native runtime support library is missing beside compiler: '" +
            library.string() + "'");
    std::ifstream input(library, std::ios::binary);
    if (!input)
        throw std::runtime_error(
            "native runtime support library is not readable: '" +
            library.string() + "'");
    return library;
}

} // namespace

TargetInfo detect_target() {
#if !defined(__linux__) || !defined(__x86_64__)
    throw std::runtime_error(
        "native backend currently supports only x86-64 Linux with the System V AMD64 ABI");
#else
    struct utsname host {};
    if (uname(&host) != 0)
        throw std::runtime_error("cannot detect native host target");
    if (std::string(host.sysname) != "Linux" ||
        std::string(host.machine) != "x86_64")
        throw std::runtime_error(
            "native backend currently supports only x86-64 Linux with the System V AMD64 ABI");

    for (const char* tool : {"g++", "as", "ld"})
        if (run_process({tool, "--version"}, true) != 0)
            throw std::runtime_error(std::string("required native tool is unavailable: ") +
                                     tool);
    return {"x86_64-linux-gnu", "System V AMD64 ABI", "g++", "GNU as",
            "GNU ld"};
#endif
}

std::string emit_assembly(const ir::Module& module) {
    (void)detect_target();
    return emit_module_assembly(module);
}

void build_executable(const ir::Module& module, const std::string& output_path) {
    (void)detect_target();
    const std::string assembly = emit_module_assembly(module);
    const std::filesystem::path runtime_library = runtime_library_path();
    if (output_path.empty())
        throw std::invalid_argument("native output path cannot be empty");

    std::error_code error;
    const std::filesystem::path output =
        std::filesystem::absolute(output_path, error);
    if (error) throw std::runtime_error("cannot resolve native output path");
    const std::filesystem::path parent =
        output.has_parent_path() ? output.parent_path()
                                 : std::filesystem::current_path();
    if (!std::filesystem::is_directory(parent))
        throw std::runtime_error("native output directory does not exist: " +
                                 parent.string());
    if (std::filesystem::exists(output))
        throw std::runtime_error("refusing to overwrite existing native output: " +
                                 output.string());

    TemporaryDirectory temporary(parent);
    const std::filesystem::path assembly_path = temporary.path() / "module.s";
    const std::filesystem::path executable_path = temporary.path() / "program";
    write_file(assembly_path, assembly);

    const std::vector<std::string> command = {
        "g++", "-std=c++17", "-O2", assembly_path.string(),
        runtime_library.string(), "-o", executable_path.string()};
    const int status = run_process(command, false);
    if (status != 0)
        throw std::runtime_error("native assembly or link failed (g++ exit " +
                                 std::to_string(status) + ")");
    if (link(executable_path.c_str(), output.c_str()) != 0) {
        if (errno == EEXIST)
            throw std::runtime_error("refusing to overwrite existing native output: " +
                                     output.string());
        throw std::runtime_error("cannot install native executable '" +
                                 output.string() + "': " +
                                 std::strerror(errno));
    }
}

} // namespace rolang::native
