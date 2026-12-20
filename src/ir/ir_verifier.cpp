#include "ir/ir_verifier.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace rolang::ir {
namespace {

bool valid_type(ValueType type) {
    switch (type) {
        case ValueType::Dynamic:
        case ValueType::Int64:
        case ValueType::Float64:
        case ValueType::Boolean:
        case ValueType::String:
        case ValueType::List:
        case ValueType::Null:
        case ValueType::Function:
            return true;
    }
    return false;
}

bool numeric(ValueType type) {
    return type == ValueType::Int64 || type == ValueType::Float64;
}

struct Definition {
    ValueType type;
    BlockId block;
    std::size_t instruction;
};

struct StoreTarget {
    bool ambiguous = false;
    std::optional<FunctionId> function;
};

class Verifier {
public:
    explicit Verifier(const Module& module) : module_(module) {}

    std::vector<VerificationDiagnostic> run() {
        verify_module();
        return std::move(diagnostics_);
    }

private:
    const Module& module_;
    std::vector<VerificationDiagnostic> diagnostics_;
    std::unordered_map<FunctionId, std::size_t> functions_by_id_;
    std::map<std::pair<FunctionId, TemporaryId>, FunctionId> make_function_values_;
    std::unordered_map<std::string, FunctionId> module_functions_;
    std::unordered_set<std::string> ambiguous_module_functions_;

    void report(const Function& function, std::optional<BlockId> block,
                std::optional<std::size_t> instruction, std::optional<TemporaryId> value,
                std::string message) {
        diagnostics_.push_back(
            {function.name, function.id, block, instruction, value, std::move(message)});
    }

    void report_module(std::string message) {
        diagnostics_.push_back(
            {"<module>", module_.entry, std::nullopt, std::nullopt, std::nullopt,
             std::move(message)});
    }

    static std::optional<Value> result_of(const InstructionData& data) {
        return std::visit([](const auto& instruction) -> std::optional<Value> {
            using T = std::decay_t<decltype(instruction)>;
            if constexpr (std::is_same_v<T, StoreVariable>) {
                return std::nullopt;
            } else if constexpr (std::is_same_v<T, IndexSet>) {
                return std::nullopt;
            } else {
                return instruction.result;
            }
        }, data);
    }

    static void for_each_operand(const InstructionData& data,
                                const std::function<void(Value)>& use) {
        std::visit([&](const auto& instruction) {
            using T = std::decay_t<decltype(instruction)>;
            if constexpr (std::is_same_v<T, StoreVariable>) {
                use(instruction.source);
            } else if constexpr (std::is_same_v<T, UnaryOperation> ||
                                 std::is_same_v<T, Truthiness>) {
                use(instruction.operand);
            } else if constexpr (std::is_same_v<T, BinaryOperation>) {
                use(instruction.left);
                use(instruction.right);
            } else if constexpr (std::is_same_v<T, Call>) {
                use(instruction.callee);
                for (Value argument : instruction.arguments) use(argument);
            } else if constexpr (std::is_same_v<T, MakeList>) {
                for (Value element : instruction.elements) use(element);
            } else if constexpr (std::is_same_v<T, IndexGet>) {
                use(instruction.list);
                use(instruction.index);
            } else if constexpr (std::is_same_v<T, IndexSet>) {
                use(instruction.list);
                use(instruction.index);
                use(instruction.source);
            }
        }, data);
    }

    void verify_module() {
        std::size_t module_entries = 0;
        std::optional<FunctionId> module_entry_id;
        for (std::size_t index = 0; index < module_.functions.size(); ++index) {
            const Function& function = module_.functions[index];
            const auto inserted = functions_by_id_.emplace(function.id, index);
            if (!inserted.second) {
                report(function, std::nullopt, std::nullopt, std::nullopt,
                       "duplicate function identifier");
            }
            if (function.id != index) {
                report(function, std::nullopt, std::nullopt, std::nullopt,
                       "function identifier must match its module index");
            }
            if (function.name.empty()) {
                report(function, std::nullopt, std::nullopt, std::nullopt,
                       "function name cannot be empty");
            }
            if (function.module_entry) {
                ++module_entries;
                module_entry_id = function.id;
            }
        }

        if (module_.functions.empty()) {
            report_module("module must contain at least one function");
        } else if (module_.entry >= module_.functions.size()) {
            report_module("entry function identifier does not refer to a module function");
        }
        if (module_entries != 1) {
            report_module("module must contain exactly one module-entry function");
        } else if (module_entry_id && *module_entry_id != module_.entry) {
            report_module("entry identifier does not name the module-entry function");
        }

        for (const Function& function : module_.functions) {
            for (const BasicBlock& block : function.blocks) {
                for (const Instruction& instruction : block.instructions) {
                    if (const auto* make_function =
                            std::get_if<MakeFunction>(&instruction.data)) {
                        make_function_values_[{function.id, make_function->result.id}] =
                            make_function->function;
                    }
                }
            }
        }
        collect_module_function_bindings();

        for (const Function& function : module_.functions) verify_function(function);
    }

    void collect_module_function_bindings() {
        const auto entry = functions_by_id_.find(module_.entry);
        if (entry == functions_by_id_.end()) return;
        const Function& function = module_.functions[entry->second];
        std::unordered_map<std::string, StoreTarget> stores;
        for (const BasicBlock& block : function.blocks) {
            for (const Instruction& instruction : block.instructions) {
                const auto* store = std::get_if<StoreVariable>(&instruction.data);
                if (!store) continue;
                StoreTarget& target = stores[store->name];
                const auto known = make_function_values_.find(
                    {function.id, store->source.id});
                if (known == make_function_values_.end()) {
                    target.ambiguous = true;
                    target.function.reset();
                } else if (!target.ambiguous && target.function &&
                           *target.function != known->second) {
                    target.ambiguous = true;
                    target.function.reset();
                } else if (!target.ambiguous) {
                    target.function = known->second;
                }
            }
        }
        for (const auto& [name, target] : stores) {
            if (target.function && !target.ambiguous)
                module_functions_.emplace(name, *target.function);
            else
                ambiguous_module_functions_.insert(name);
        }
    }

    std::map<BlockId, std::set<BlockId>> predecessors(const Function& function) {
        std::map<BlockId, std::set<BlockId>> result;
        for (const BasicBlock& block : function.blocks) result.emplace(block.id, std::set<BlockId>{});
        for (const BasicBlock& block : function.blocks) {
            if (!block.terminator) continue;
            std::visit([&](const auto& terminator) {
                using T = std::decay_t<decltype(terminator)>;
                auto add_edge = [&](BlockId target) {
                    auto target_block = result.find(target);
                    if (target_block == result.end()) {
                        report(function, block.id, std::nullopt, std::nullopt,
                               "branch target bb" + std::to_string(target) +
                                   " does not exist");
                    } else {
                        target_block->second.insert(block.id);
                    }
                };
                if constexpr (std::is_same_v<T, Branch>) {
                    add_edge(terminator.target);
                } else if constexpr (std::is_same_v<T, BranchTruthy>) {
                    add_edge(terminator.if_true);
                    add_edge(terminator.if_false);
                }
            }, block.terminator->data);
        }
        return result;
    }

    std::map<BlockId, std::set<BlockId>> dominators(
        const Function& function, const std::map<BlockId, std::set<BlockId>>& pred) {
        std::map<BlockId, std::set<BlockId>> dom;
        if (function.blocks.empty()) return dom;
        std::set<BlockId> all;
        for (const auto& block : function.blocks) all.insert(block.id);

        std::set<BlockId> reachable;
        if (all.count(0) != 0) {
            std::vector<BlockId> pending{0};
            while (!pending.empty()) {
                const BlockId current = pending.back();
                pending.pop_back();
                if (!reachable.insert(current).second) continue;
                const auto found = std::find_if(
                    function.blocks.begin(), function.blocks.end(),
                    [current](const BasicBlock& block) { return block.id == current; });
                if (found == function.blocks.end() || !found->terminator) continue;
                std::visit([&](const auto& terminator) {
                    using T = std::decay_t<decltype(terminator)>;
                    if constexpr (std::is_same_v<T, Branch>) {
                        if (all.count(terminator.target)) pending.push_back(terminator.target);
                    } else if constexpr (std::is_same_v<T, BranchTruthy>) {
                        if (all.count(terminator.if_true)) pending.push_back(terminator.if_true);
                        if (all.count(terminator.if_false)) pending.push_back(terminator.if_false);
                    }
                }, found->terminator->data);
            }
        }

        for (BlockId block : all)
            dom[block] = (block == 0 || reachable.count(block) == 0)
                             ? std::set<BlockId>{block} : reachable;

        bool changed = true;
        while (changed) {
            changed = false;
            for (BlockId block : reachable) {
                if (block == 0) continue;
                std::set<BlockId> next;
                bool first = true;
                for (BlockId predecessor : pred.at(block)) {
                    if (reachable.count(predecessor) == 0) continue;
                    if (first) {
                        next = dom.at(predecessor);
                        first = false;
                    } else {
                        std::set<BlockId> intersection;
                        std::set_intersection(next.begin(), next.end(),
                                              dom.at(predecessor).begin(),
                                              dom.at(predecessor).end(),
                                              std::inserter(intersection, intersection.end()));
                        next = std::move(intersection);
                    }
                }
                if (first) next.clear();
                next.insert(block);
                if (next != dom.at(block)) {
                    dom[block] = std::move(next);
                    changed = true;
                }
            }
        }
        return dom;
    }

    void verify_function(const Function& function) {
        if (function.blocks.empty()) {
            report(function, std::nullopt, std::nullopt, std::nullopt,
                   "function must contain an entry basic block");
            return;
        }

        for (std::size_t index = 0; index < function.blocks.size(); ++index) {
            if (function.blocks[index].id != index) {
                report(function, function.blocks[index].id, std::nullopt, std::nullopt,
                       "basic-block identifier must match its function index");
            }
            if (!function.blocks[index].terminator) {
                report(function, function.blocks[index].id, std::nullopt, std::nullopt,
                       "basic block is missing its terminator");
            }
        }
        if (function.blocks.front().id != 0) {
            report(function, function.blocks.front().id, std::nullopt, std::nullopt,
                   "first basic block must have identifier bb0");
        }
        std::unordered_set<std::string> parameter_names;
        for (const std::string& parameter : function.parameters) {
            if (parameter.empty()) {
                report(function, std::nullopt, std::nullopt, std::nullopt,
                       "function parameter name cannot be empty");
            } else if (!parameter_names.insert(parameter).second) {
                report(function, std::nullopt, std::nullopt, std::nullopt,
                       "duplicate function parameter '" + parameter + "'");
            }
        }
        if (function.module_entry && !function.parameters.empty()) {
            report(function, std::nullopt, std::nullopt, std::nullopt,
                   "module-entry function cannot have parameters");
        }

        const auto pred = predecessors(function);
        const auto dom = dominators(function, pred);
        std::unordered_map<TemporaryId, Definition> definitions;

        for (const BasicBlock& block : function.blocks) {
            for (std::size_t index = 0; index < block.instructions.size(); ++index) {
                const auto result = result_of(block.instructions[index].data);
                if (!result) continue;
                if (!valid_type(result->type)) {
                    report(function, block.id, index, result->id,
                           "instruction defines a value with an invalid type tag");
                }
                if (const auto inserted = definitions.emplace(
                        result->id, Definition{result->type, block.id, index});
                    !inserted.second) {
                    report(function, block.id, index, result->id,
                           "temporary value is defined more than once");
                }
            }
        }

        std::unordered_set<std::string> local_names;
        local_names.insert(function.parameters.begin(), function.parameters.end());
        const auto local_functions =
            collect_local_function_bindings(function, local_names);
        std::unordered_map<TemporaryId, FunctionId> loaded_functions;
        std::unordered_map<TemporaryId, std::string> loaded_names;
        for (const BasicBlock& block : function.blocks) {
            for (const Instruction& instruction : block.instructions) {
                if (const auto* load = std::get_if<LoadVariable>(&instruction.data)) {
                    loaded_names[load->result.id] = load->name;
                    const auto local = local_functions.find(load->name);
                    if (local != local_functions.end()) {
                        loaded_functions[load->result.id] = local->second;
                    } else if (local_names.count(load->name) != 0) {
                        continue;
                    } else if (function.module_entry) {
                        const auto global = module_functions_.find(load->name);
                        if (global != module_functions_.end())
                            loaded_functions[load->result.id] = global->second;
                    } else if (ambiguous_module_functions_.count(load->name) == 0) {
                        const auto global = module_functions_.find(load->name);
                        if (global != module_functions_.end())
                            loaded_functions[load->result.id] = global->second;
                    }
                }
            }
        }

        for (const BasicBlock& block : function.blocks) {
            for (std::size_t index = 0; index < block.instructions.size(); ++index) {
                const Instruction& instruction = block.instructions[index];
                verify_instruction(function, block, index, instruction, definitions, pred, dom,
                                   local_names, loaded_functions, loaded_names);
            }
            if (block.terminator)
                verify_terminator(function, block, definitions, dom);
        }
    }

    std::unordered_map<std::string, FunctionId> collect_local_function_bindings(
        const Function& function, std::unordered_set<std::string>& local_names) {
        std::unordered_map<std::string, StoreTarget> stores;
        for (const BasicBlock& block : function.blocks) {
            for (const Instruction& instruction : block.instructions) {
                const auto* store = std::get_if<StoreVariable>(&instruction.data);
                if (!store) continue;
                local_names.insert(store->name);
                StoreTarget& target = stores[store->name];
                const auto known = make_function_values_.find(
                    {function.id, store->source.id});
                if (known == make_function_values_.end()) {
                    target.ambiguous = true;
                    target.function.reset();
                } else if (!target.ambiguous && target.function &&
                           *target.function != known->second) {
                    target.ambiguous = true;
                    target.function.reset();
                } else if (!target.ambiguous) {
                    target.function = known->second;
                }
            }
        }
        std::unordered_map<std::string, FunctionId> result;
        for (const auto& [name, target] : stores)
            if (target.function && !target.ambiguous) result.emplace(name, *target.function);
        return result;
    }

    bool use_value(const Function& function, BlockId use_block, std::size_t use_index,
                   Value value, const std::unordered_map<TemporaryId, Definition>& definitions,
                   const std::map<BlockId, std::set<BlockId>>& dom,
                   std::optional<std::size_t> instruction, bool edge_use = false,
                   std::optional<BlockId> diagnostic_block = std::nullopt) {
        const BlockId reported_block = diagnostic_block.value_or(use_block);
        if (!valid_type(value.type)) {
            report(function, reported_block, instruction, value.id,
                   "operand uses a value with an invalid type tag");
            return false;
        }
        const auto found = definitions.find(value.id);
        if (found == definitions.end()) {
            report(function, reported_block, instruction, value.id,
                   "temporary value is used but has no definition in this function");
            return false;
        }
        if (found->second.type != value.type) {
            report(function, reported_block, instruction, value.id,
                   "operand type does not match the temporary's definition type");
        }
        const Definition& definition = found->second;
        if (definition.block == use_block) {
            if (definition.instruction >= use_index) {
                report(function, reported_block, instruction, value.id,
                       "temporary value is used before its definition");
                return false;
            }
        } else {
            const auto dominator = dom.find(use_block);
            if (dominator == dom.end() ||
                dominator->second.count(definition.block) == 0) {
                report(function, reported_block, instruction, value.id,
                       edge_use
                           ? "temporary definition does not dominate the phi incoming edge"
                           : "temporary definition does not dominate this use");
                return false;
            }
        }
        return true;
    }

    void verify_instruction(
        const Function& function, const BasicBlock& block, std::size_t index,
        const Instruction& instruction,
        const std::unordered_map<TemporaryId, Definition>& definitions,
        const std::map<BlockId, std::set<BlockId>>& pred,
        const std::map<BlockId, std::set<BlockId>>& dom,
        const std::unordered_set<std::string>& local_names,
        const std::unordered_map<TemporaryId, FunctionId>& loaded_functions,
        const std::unordered_map<TemporaryId, std::string>& loaded_names) {
        const auto check_use = [&](Value value) {
            use_value(function, block.id, index, value, definitions, dom, index);
        };
        for_each_operand(instruction.data, check_use);

        std::visit([&](const auto& data) {
            using T = std::decay_t<decltype(data)>;
            if constexpr (std::is_same_v<T, Constant>) {
                verify_constant(function, block.id, index, data);
            } else if constexpr (std::is_same_v<T, LoadVariable>) {
                if (data.name.empty())
                    report(function, block.id, index, data.result.id,
                           "load instruction has an empty variable name");
            } else if constexpr (std::is_same_v<T, StoreVariable>) {
                if (data.name.empty())
                    report(function, block.id, index, data.source.id,
                           "store instruction has an empty variable name");
            } else if constexpr (std::is_same_v<T, UnaryOperation>) {
                verify_unary(function, block.id, index, data);
            } else if constexpr (std::is_same_v<T, BinaryOperation>) {
                verify_binary(function, block.id, index, data);
            } else if constexpr (std::is_same_v<T, Call>) {
                verify_call(function, block.id, index, data, loaded_functions,
                            loaded_names, local_names);
            } else if constexpr (std::is_same_v<T, MakeList>) {
                if (data.result.type != ValueType::List)
                    report(function, block.id, index, data.result.id,
                           "make_list result must have List type");
            } else if constexpr (std::is_same_v<T, IndexGet>) {
                if (data.result.type != ValueType::Dynamic)
                    report(function, block.id, index, data.result.id,
                           "index result must have Dynamic type");
            } else if constexpr (std::is_same_v<T, IndexSet>) {
                return;
            } else if constexpr (std::is_same_v<T, MakeFunction>) {
                if (data.result.type != ValueType::Function)
                    report(function, block.id, index, data.result.id,
                           "make_function result must have Function type");
                if (functions_by_id_.count(data.function) == 0)
                    report(function, block.id, index, data.result.id,
                           "make_function references invalid function #" +
                               std::to_string(data.function));
                else if (module_.functions[functions_by_id_.at(data.function)].module_entry)
                    report(function, block.id, index, data.result.id,
                           "make_function cannot reference the module-entry function");
            } else if constexpr (std::is_same_v<T, Truthiness>) {
                if (data.result.type != ValueType::Boolean)
                    report(function, block.id, index, data.result.id,
                           "truthiness result must have Boolean type");
            } else if constexpr (std::is_same_v<T, Phi>) {
                verify_phi(function, block.id, index, data, pred, definitions, dom);
            }

        }, instruction.data);
    }

    void verify_constant(const Function& function, BlockId block, std::size_t index,
                         const Constant& constant) {
        const bool matches = std::visit([&](const auto& value) {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, std::monostate>)
                return constant.result.type == ValueType::Null;
            else if constexpr (std::is_same_v<T, std::int64_t>)
                return constant.result.type == ValueType::Int64;
            else if constexpr (std::is_same_v<T, double>)
                return constant.result.type == ValueType::Float64 && std::isfinite(value);
            else if constexpr (std::is_same_v<T, bool>)
                return constant.result.type == ValueType::Boolean;
            else
                return constant.result.type == ValueType::String;
        }, constant.value);
        if (!matches)
            report(function, block, index, constant.result.id,
                   "constant payload does not match its declared type or is non-finite");
    }

    void verify_unary(const Function& function, BlockId block, std::size_t index,
                      const UnaryOperation& operation) {
        ValueType expected = ValueType::Dynamic;
        if (operation.op == "not") {
            expected = ValueType::Boolean;
        } else if (operation.op == "+" || operation.op == "-") {
            if (!numeric(operation.operand.type) &&
                operation.operand.type != ValueType::Dynamic) {
                report(function, block, index, operation.operand.id,
                       "numeric unary operator requires a numeric or Dynamic operand");
                return;
            }
            expected = operation.operand.type;
        } else {
            report(function, block, index, operation.result.id,
                   "unknown unary operator '" + operation.op + "'");
            return;
        }
        if (operation.result.type != expected)
            report(function, block, index, operation.result.id,
                   "unary operator result type is inconsistent with its operand and operator");
    }

    void verify_binary(const Function& function, BlockId block, std::size_t index,
                       const BinaryOperation& operation) {
        const std::string& op = operation.op;
        ValueType expected = ValueType::Dynamic;
        const bool has_dynamic = operation.left.type == ValueType::Dynamic ||
                                 operation.right.type == ValueType::Dynamic;
        if (op == "==" || op == "!=") {
            expected = ValueType::Boolean;
        } else if (op == "<" || op == "<=" || op == ">" || op == ">=") {
            if ((!numeric(operation.left.type) && operation.left.type != ValueType::Dynamic) ||
                (!numeric(operation.right.type) && operation.right.type != ValueType::Dynamic)) {
                report(function, block, index, operation.result.id,
                       "relational comparison requires numeric or Dynamic operands");
                return;
            }
            expected = ValueType::Boolean;
        } else if (op == "+") {
            if (has_dynamic) {
                expected = ValueType::Dynamic;
            } else if (operation.left.type == ValueType::String &&
                       operation.right.type == ValueType::String) {
                expected = ValueType::String;
            } else if (numeric(operation.left.type) && numeric(operation.right.type)) {
                expected = operation.left.type == ValueType::Int64 &&
                                   operation.right.type == ValueType::Int64
                               ? ValueType::Int64 : ValueType::Float64;
            } else {
                report(function, block, index, operation.result.id,
                       "addition operands must be two numbers, two strings, or include Dynamic");
                return;
            }
        } else if (op == "-" || op == "*") {
            if (has_dynamic) {
                expected = ValueType::Dynamic;
            } else if (numeric(operation.left.type) && numeric(operation.right.type)) {
                expected = operation.left.type == ValueType::Int64 &&
                                   operation.right.type == ValueType::Int64
                               ? ValueType::Int64 : ValueType::Float64;
            } else {
                report(function, block, index, operation.result.id,
                       "arithmetic operands must be numeric or Dynamic");
                return;
            }
        } else if (op == "/") {
            if (has_dynamic) {
                expected = ValueType::Dynamic;
            } else if (numeric(operation.left.type) && numeric(operation.right.type)) {
                expected = ValueType::Float64;
            } else {
                report(function, block, index, operation.result.id,
                       "division operands must be numeric or Dynamic");
                return;
            }
        } else if (op == "//" || op == "%") {
            if (has_dynamic) {
                expected = ValueType::Dynamic;
            } else if (numeric(operation.left.type) && numeric(operation.right.type)) {
                expected = operation.left.type == ValueType::Int64 &&
                                   operation.right.type == ValueType::Int64
                               ? ValueType::Int64 : ValueType::Float64;
            } else {
                report(function, block, index, operation.result.id,
                       "division or remainder operands must be numeric or Dynamic");
                return;
            }
        } else if (op == "**") {
            if (has_dynamic) {
                expected = ValueType::Dynamic;
            } else if (numeric(operation.left.type) && numeric(operation.right.type)) {
                expected = ValueType::Float64;
                if (operation.left.type == ValueType::Int64 &&
                    operation.right.type == ValueType::Int64 &&
                    (operation.result.type == ValueType::Int64 ||
                     operation.result.type == ValueType::Float64 ||
                     operation.result.type == ValueType::Dynamic))
                    return;
            } else {
                report(function, block, index, operation.result.id,
                       "power operands must be numeric or Dynamic");
                return;
            }
        } else {
            report(function, block, index, operation.result.id,
                   "unknown binary operator '" + op + "'");
            return;
        }
        if (operation.result.type != expected)
            report(function, block, index, operation.result.id,
                   "binary operator result type is inconsistent with its operands and operator");
    }

    void verify_call(
        const Function& function, BlockId block, std::size_t index, const Call& call,
        const std::unordered_map<TemporaryId, FunctionId>& loaded_functions,
        const std::unordered_map<TemporaryId, std::string>& loaded_names,
        const std::unordered_set<std::string>& local_names) {
        if (call.callee.type != ValueType::Function &&
            call.callee.type != ValueType::Dynamic) {
            report(function, block, index, call.callee.id,
                   "call target must have Function or Dynamic type");
            return;
        }
        std::optional<FunctionId> resolved_function;
        if (const auto loaded = loaded_functions.find(call.callee.id);
            loaded != loaded_functions.end()) {
            resolved_function = loaded->second;
        } else if (const auto direct = make_function_values_.find(
                       {function.id, call.callee.id});
                   direct != make_function_values_.end()) {
            resolved_function = direct->second;
        }

        if (resolved_function) {
            const auto found = functions_by_id_.find(*resolved_function);
            if (found == functions_by_id_.end()) {
                report(function, block, index, call.callee.id,
                       "call target resolves to an invalid function identifier");
                return;
            }
            const Function& callee = module_.functions[found->second];
            if (call.arguments.size() != callee.parameters.size()) {
                report(function, block, index, call.callee.id,
                       "call to @" + callee.name + " expects " +
                           std::to_string(callee.parameters.size()) + " argument(s), got " +
                           std::to_string(call.arguments.size()));
            }
            return;
        }

        const auto name = loaded_names.find(call.callee.id);
        if (name == loaded_names.end()) return;
        const std::string& builtin = name->second;
        if (local_names.count(builtin) != 0 ||
            module_functions_.count(builtin) != 0 ||
            ambiguous_module_functions_.count(builtin) != 0)
            return;
        if (builtin == "print" && call.result.type != ValueType::Null) {
            report(function, block, index, call.result.id,
                   "built-in print call result must have Null type");
        } else if (builtin == "len") {
            if (call.result.type != ValueType::Int64)
                report(function, block, index, call.result.id,
                       "built-in len call result must have Int64 type");
        } else if (builtin == "append") {
            if (call.result.type != ValueType::Null)
                report(function, block, index, call.result.id,
                       "built-in append call result must have Null type");
        }
    }

    void verify_phi(const Function& function, BlockId block, std::size_t index,
                    const Phi& phi, const std::map<BlockId, std::set<BlockId>>& pred,
                    const std::unordered_map<TemporaryId, Definition>& definitions,
                    const std::map<BlockId, std::set<BlockId>>& dom) {
        if (phi.incoming.empty()) {
            report(function, block, index, phi.result.id,
                   "phi instruction must have at least one incoming value");
            return;
        }
        std::set<BlockId> seen;
        for (const auto& [predecessor, value] : phi.incoming) {
            if (!seen.insert(predecessor).second) {
                report(function, block, index, phi.result.id,
                       "phi has duplicate incoming entry for bb" +
                           std::to_string(predecessor));
                continue;
            }
            const auto block_predecessors = pred.find(block);
            if (block_predecessors == pred.end() ||
                block_predecessors->second.count(predecessor) == 0) {
                report(function, block, index, phi.result.id,
                       "phi incoming block bb" + std::to_string(predecessor) +
                           " is not a predecessor of this block");
                continue;
            }
            const auto pred_block = std::find_if(
                function.blocks.begin(), function.blocks.end(),
                [predecessor](const BasicBlock& candidate) {
                    return candidate.id == predecessor;
                });
            const std::size_t edge_index =
                pred_block == function.blocks.end() ? 0 : pred_block->instructions.size();
            use_value(function, predecessor, edge_index, value, definitions, dom,
                      index, true, block);
            if (value.type != phi.result.type)
                report(function, block, index, value.id,
                       "phi incoming value type does not match the phi result type");
        }
        const auto block_predecessors = pred.find(block);
        if (block_predecessors != pred.end() && seen != block_predecessors->second)
            report(function, block, index, phi.result.id,
                   "phi must provide exactly one incoming value for each predecessor");
    }

    void verify_terminator(
        const Function& function, const BasicBlock& block,
        const std::unordered_map<TemporaryId, Definition>& definitions,
        const std::map<BlockId, std::set<BlockId>>& dom) {
        const std::size_t end_index = block.instructions.size();
        std::visit([&](const auto& terminator) {
            using T = std::decay_t<decltype(terminator)>;
            if constexpr (std::is_same_v<T, Return>) {
                if (terminator.value)
                    use_value(function, block.id, end_index, *terminator.value,
                              definitions, dom, std::nullopt);
            } else if constexpr (std::is_same_v<T, BranchTruthy>) {
                use_value(function, block.id, end_index, terminator.condition,
                          definitions, dom, std::nullopt);
            } else if constexpr (std::is_same_v<T, Unreachable>) {
                return;
            } else if constexpr (!std::is_same_v<T, Branch>) {
                report(function, block.id, std::nullopt, std::nullopt,
                       "unknown basic-block terminator");
            }
        }, block.terminator->data);
    }
};

} // namespace

std::vector<VerificationDiagnostic> verify(const Module& module) {
    return Verifier(module).run();
}

std::string format_diagnostic(const VerificationDiagnostic& diagnostic) {
    std::ostringstream out;
    out << "IR verification error in function @" << diagnostic.function << '#'
        << diagnostic.function_id;
    if (diagnostic.block) out << " bb" << *diagnostic.block;
    if (diagnostic.instruction) out << " instruction " << *diagnostic.instruction;
    if (diagnostic.value) out << " %" << *diagnostic.value;
    out << ": " << diagnostic.message;
    return out.str();
}

} // namespace rolang::ir
