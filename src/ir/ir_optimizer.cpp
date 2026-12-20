#include "ir/ir_optimizer.hpp"

#include "backend.hpp"
#include "ir/ir_verifier.hpp"

#include <algorithm>
#include <cmath>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace rolang::ir {
namespace {

using ConstantMap = std::unordered_map<TemporaryId, ConstantValue>;

std::optional<ConstantValue> constant_for(Value value, const ConstantMap& constants) {
    const auto found = constants.find(value.id);
    if (found == constants.end()) return std::nullopt;
    return found->second;
}

rolang::Value runtime_value(const ConstantValue& constant) {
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

std::optional<ConstantValue> ir_constant(const rolang::Value& value) {
    switch (value.type()) {
        case rolang::ValueType::Null:
            return ConstantValue{std::monostate{}};
        case rolang::ValueType::Int64:
            return ConstantValue{*value.get_int64()};
        case rolang::ValueType::Float64:
            return ConstantValue{*value.get_float64()};
        case rolang::ValueType::Boolean:
            return ConstantValue{*value.get_boolean()};
        case rolang::ValueType::String:
            return ConstantValue{*value.get_string()};
        case rolang::ValueType::List:
        case rolang::ValueType::Function:
        case rolang::ValueType::BuiltinFunction:
            return std::nullopt;
    }
    return std::nullopt;
}

ValueType value_type(const ConstantValue& value) {
    return std::visit([](const auto& item) {
        using T = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<T, std::monostate>) return ValueType::Null;
        else if constexpr (std::is_same_v<T, std::int64_t>) return ValueType::Int64;
        else if constexpr (std::is_same_v<T, double>) return ValueType::Float64;
        else if constexpr (std::is_same_v<T, bool>) return ValueType::Boolean;
        else return ValueType::String;
    }, value);
}

std::optional<ConstantValue> fold_instruction(const InstructionData& data,
                                              const ConstantMap& constants) {
    try {
        if (const auto* unary = std::get_if<UnaryOperation>(&data)) {
            const auto operand = constant_for(unary->operand, constants);
            if (!operand) return std::nullopt;
            return ir_constant(rolang::ValueOperations::unary(
                unary->op, runtime_value(*operand)));
        }
        if (const auto* binary = std::get_if<BinaryOperation>(&data)) {
            const auto left = constant_for(binary->left, constants);
            const auto right = constant_for(binary->right, constants);
            if (!left || !right) return std::nullopt;
            return ir_constant(rolang::ValueOperations::binary(
                binary->op, runtime_value(*left), runtime_value(*right)));
        }
        if (const auto* truthiness = std::get_if<Truthiness>(&data)) {
            const auto operand = constant_for(truthiness->operand, constants);
            if (!operand) return std::nullopt;
            return ConstantValue{rolang::ValueOperations::truthy(
                runtime_value(*operand))};
        }
    } catch (const std::runtime_error&) {
        return std::nullopt;
    }
    return std::nullopt;
}

bool type_matches(ValueType type, const ConstantValue& value) {
    return type == value_type(value);
}

bool fold_function(Function& function, std::size_t& rewrites) {
    bool changed = false;
    for (BasicBlock& block : function.blocks) {
        ConstantMap constants;
        for (Instruction& instruction : block.instructions) {
            if (const auto* constant = std::get_if<Constant>(&instruction.data)) {
                constants[constant->result.id] = constant->value;
                continue;
            }

            const auto result = std::visit(
                [](const auto& item) -> std::optional<Value> {
                    using T = std::decay_t<decltype(item)>;
                    if constexpr (std::is_same_v<T, StoreVariable> ||
                                  std::is_same_v<T, IndexSet>)
                        return std::nullopt;
                    else
                        return item.result;
                },
                instruction.data);
            if (!result) continue;

            const auto folded = fold_instruction(instruction.data, constants);
            if (!folded || !type_matches(result->type, *folded)) continue;
            instruction.data = Constant{*result, *folded};
            constants[result->id] = *folded;
            ++rewrites;
            changed = true;
        }
    }
    return changed;
}

bool propagate_function(Function& function, std::size_t& rewrites) {
    bool changed = false;
    for (BasicBlock& block : function.blocks) {
        ConstantMap constants;
        std::unordered_map<std::string, ConstantValue> known_variables;
        for (Instruction& instruction : block.instructions) {
            if (const auto* constant = std::get_if<Constant>(&instruction.data)) {
                constants[constant->result.id] = constant->value;
                continue;
            }
            if (auto* store = std::get_if<StoreVariable>(&instruction.data)) {
                const auto source = constant_for(store->source, constants);
                if (source) known_variables[store->name] = *source;
                else known_variables.erase(store->name);
                continue;
            }
            if (auto* load = std::get_if<LoadVariable>(&instruction.data)) {
                const auto known = known_variables.find(load->name);
                if (known != known_variables.end() &&
                    type_matches(load->result.type, known->second)) {
                    instruction.data = Constant{load->result, known->second};
                    constants[load->result.id] = known->second;
                    ++rewrites;
                    changed = true;
                }
                continue;
            }

            if (std::holds_alternative<Call>(instruction.data))
                known_variables.clear();
        }
    }
    return changed;
}

enum class FactKind { Top, Unknown, Constant };

struct VariableFact {
    FactKind kind = FactKind::Top;
    ConstantValue value = std::monostate{};
};

using VariableState = std::vector<VariableFact>;
using VariableIndices = std::unordered_map<std::string, std::size_t>;
using TemporaryFacts = std::unordered_map<TemporaryId, VariableFact>;

VariableFact unknown_fact() {
    return {FactKind::Unknown, std::monostate{}};
}

VariableFact constant_fact(const ConstantValue& value) {
    return {FactKind::Constant, value};
}

bool same_constant_value(const ConstantValue& left, const ConstantValue& right) {
    if (left.index() != right.index()) return false;
    return std::visit([](const auto& left_value, const auto& right_value) {
        using Left = std::decay_t<decltype(left_value)>;
        using Right = std::decay_t<decltype(right_value)>;
        if constexpr (!std::is_same_v<Left, Right>) {
            return false;
        } else if constexpr (std::is_same_v<Left, double>) {
            return left_value == right_value &&
                   (left_value != 0.0 ||
                    std::signbit(left_value) == std::signbit(right_value));
        } else {
            return left_value == right_value;
        }
    }, left, right);
}

VariableFact meet_facts(const VariableFact& left, const VariableFact& right) {
    if (left.kind == FactKind::Top) return right;
    if (right.kind == FactKind::Top) return left;
    if (left.kind == FactKind::Unknown || right.kind == FactKind::Unknown)
        return unknown_fact();
    return same_constant_value(left.value, right.value) ? left : unknown_fact();
}

bool same_fact(const VariableFact& left, const VariableFact& right) {
    return left.kind == right.kind &&
           (left.kind != FactKind::Constant ||
            same_constant_value(left.value, right.value));
}

bool same_state(const VariableState& left, const VariableState& right) {
    if (left.size() != right.size()) return false;
    for (std::size_t index = 0; index < left.size(); ++index)
        if (!same_fact(left[index], right[index])) return false;
    return true;
}

VariableState transfer_block(
    BasicBlock& block, VariableState state, const VariableIndices& variable_indices,
    const ConstantMap& defined_constants, bool rewrite_loads,
    std::size_t& rewrites, bool& changed) {
    TemporaryFacts temporary_facts;
    for (const auto& [id, value] : defined_constants)
        temporary_facts.emplace(id, constant_fact(value));

    for (Instruction& instruction : block.instructions) {
        if (const auto* constant = std::get_if<Constant>(&instruction.data)) {
            temporary_facts[constant->result.id] = constant_fact(constant->value);
            continue;
        }
        if (auto* load = std::get_if<LoadVariable>(&instruction.data)) {
            const Value result = load->result;
            const auto variable = variable_indices.find(load->name);
            VariableFact fact = variable == variable_indices.end()
                                    ? unknown_fact() : state[variable->second];
            if (fact.kind == FactKind::Constant &&
                !type_matches(result.type, fact.value))
                fact = unknown_fact();

            if (rewrite_loads && fact.kind == FactKind::Constant) {
                instruction.data = Constant{result, fact.value};
                temporary_facts[result.id] = fact;
                ++rewrites;
                changed = true;
            } else {
                temporary_facts[result.id] = fact;
            }
            continue;
        }
        if (const auto* store = std::get_if<StoreVariable>(&instruction.data)) {
            const auto variable = variable_indices.find(store->name);
            if (variable == variable_indices.end()) continue;
            const auto source = temporary_facts.find(store->source.id);
            state[variable->second] = source == temporary_facts.end()
                                          ? unknown_fact() : source->second;
            continue;
        }
        if (const auto* call = std::get_if<Call>(&instruction.data)) {
            std::fill(state.begin(), state.end(), unknown_fact());
            temporary_facts[call->result.id] = unknown_fact();
            continue;
        }

        const auto result = std::visit(
            [](const auto& data) -> std::optional<Value> {
                using T = std::decay_t<decltype(data)>;
                if constexpr (std::is_same_v<T, StoreVariable> ||
                              std::is_same_v<T, IndexSet>)
                    return std::nullopt;
                else
                    return data.result;
            },
            instruction.data);
        if (result) temporary_facts[result->id] = unknown_fact();
    }
    return state;
}

bool propagate_control_flow_constants(Function& function, std::size_t& rewrites) {
    if (function.blocks.empty()) return false;

    std::set<std::string> variable_names(function.parameters.begin(),
                                         function.parameters.end());
    ConstantMap defined_constants;
    for (const BasicBlock& block : function.blocks) {
        for (const Instruction& instruction : block.instructions) {
            if (const auto* store = std::get_if<StoreVariable>(&instruction.data))
                variable_names.insert(store->name);
            else if (const auto* load = std::get_if<LoadVariable>(&instruction.data))
                variable_names.insert(load->name);

            if (const auto* constant = std::get_if<Constant>(&instruction.data))
                defined_constants[constant->result.id] = constant->value;
        }
    }

    VariableIndices variable_indices;
    std::size_t next_variable = 0;
    for (const std::string& name : variable_names)
        variable_indices.emplace(name, next_variable++);

    const std::size_t block_count = function.blocks.size();
    std::unordered_map<BlockId, std::size_t> block_indices;
    for (std::size_t index = 0; index < block_count; ++index)
        block_indices.emplace(function.blocks[index].id, index);
    const auto entry = block_indices.find(0);
    if (entry == block_indices.end()) return false;

    std::vector<std::vector<std::size_t>> successors(block_count);
    for (std::size_t source = 0; source < block_count; ++source) {
        const auto& terminator = function.blocks[source].terminator;
        if (!terminator) continue;
        const auto add_successor = [&](BlockId target) {
            const auto found = block_indices.find(target);
            if (found == block_indices.end()) return;
            auto& block_successors = successors[source];
            if (std::find(block_successors.begin(), block_successors.end(),
                          found->second) == block_successors.end())
                block_successors.push_back(found->second);
        };
        std::visit([&](const auto& data) {
            using T = std::decay_t<decltype(data)>;
            if constexpr (std::is_same_v<T, Branch>) {
                add_successor(data.target);
            } else if constexpr (std::is_same_v<T, BranchTruthy>) {
                add_successor(data.if_true);
                add_successor(data.if_false);
            }
        }, terminator->data);
    }

    std::vector<bool> reachable(block_count, false);
    std::vector<std::size_t> pending{entry->second};
    while (!pending.empty()) {
        const std::size_t current = pending.back();
        pending.pop_back();
        if (reachable[current]) continue;
        reachable[current] = true;
        for (std::size_t successor : successors[current])
            if (!reachable[successor]) pending.push_back(successor);
    }

    std::vector<std::vector<std::size_t>> predecessors(block_count);
    for (std::size_t source = 0; source < block_count; ++source) {
        if (!reachable[source]) continue;
        for (std::size_t target : successors[source]) {
            if (reachable[target])
                predecessors[target].push_back(source);
        }
    }

    const auto make_state = [&](FactKind kind) {
        return VariableState(variable_names.size(),
                             VariableFact{kind, std::monostate{}});
    };
    const VariableState unknown_state = make_state(FactKind::Unknown);
    std::vector<VariableState> in_states(block_count, make_state(FactKind::Top));
    std::vector<VariableState> out_states(block_count, make_state(FactKind::Top));
    std::deque<std::size_t> worklist;
    std::vector<bool> queued(block_count, false);
    for (std::size_t index = 0; index < block_count; ++index) {
        if (!reachable[index]) continue;
        if (index == entry->second) in_states[index] = unknown_state;
        worklist.push_back(index);
        queued[index] = true;
    }

    while (!worklist.empty()) {
        const std::size_t index = worklist.front();
        worklist.pop_front();
        queued[index] = false;

        VariableState next_in = index == entry->second
                                    ? unknown_state : make_state(FactKind::Top);
        for (std::size_t predecessor : predecessors[index]) {
            for (std::size_t variable = 0; variable < next_in.size(); ++variable)
                next_in[variable] = meet_facts(next_in[variable],
                                               out_states[predecessor][variable]);
        }
        bool ignored_change = false;
        std::size_t ignored_rewrites = 0;
        VariableState next_out = transfer_block(
            function.blocks[index], next_in, variable_indices, defined_constants,
            false, ignored_rewrites, ignored_change);

        const bool changed = !same_state(next_in, in_states[index]) ||
                             !same_state(next_out, out_states[index]);
        in_states[index] = std::move(next_in);
        out_states[index] = std::move(next_out);
        if (!changed) continue;
        for (std::size_t successor : successors[index]) {
            if (reachable[successor] && !queued[successor]) {
                worklist.push_back(successor);
                queued[successor] = true;
            }
        }
    }

    bool changed = false;
    for (std::size_t index = 0; index < block_count; ++index) {
        if (!reachable[index]) continue;
        bool block_changed = false;
        (void)transfer_block(function.blocks[index], in_states[index],
                             variable_indices, defined_constants, true,
                             rewrites, block_changed);
        changed |= block_changed;
    }
    return changed;
}

bool simplify_control_flow(Function& function, std::size_t& rewrites) {
    std::unordered_map<TemporaryId, bool> boolean_constants;
    for (const BasicBlock& block : function.blocks) {
        for (const Instruction& instruction : block.instructions) {
            if (const auto* constant = std::get_if<Constant>(&instruction.data)) {
                if (const auto* value = std::get_if<bool>(&constant->value))
                    boolean_constants[constant->result.id] = *value;
            }
        }
    }

    bool changed = false;
    for (BasicBlock& block : function.blocks) {
        if (!block.terminator) continue;
        const auto* branch = std::get_if<BranchTruthy>(&block.terminator->data);
        if (!branch) continue;
        const auto condition = boolean_constants.find(branch->condition.id);
        if (condition == boolean_constants.end()) continue;

        const BlockId target = condition->second ? branch->if_true : branch->if_false;
        block.terminator->data = Branch{target};
        ++rewrites;
        changed = true;
    }

    std::unordered_map<BlockId, std::size_t> block_indices;
    for (std::size_t index = 0; index < function.blocks.size(); ++index)
        block_indices.emplace(function.blocks[index].id, index);
    if (block_indices.count(0) == 0) return changed;

    std::unordered_set<BlockId> reachable;
    std::vector<BlockId> pending{0};
    while (!pending.empty()) {
        const BlockId current = pending.back();
        pending.pop_back();
        if (!reachable.insert(current).second) continue;
        const auto found = block_indices.find(current);
        if (found == block_indices.end()) continue;
        const auto& terminator = function.blocks[found->second].terminator;
        if (!terminator) continue;
        std::visit([&](const auto& data) {
            using T = std::decay_t<decltype(data)>;
            if constexpr (std::is_same_v<T, Branch>) {
                pending.push_back(data.target);
            } else if constexpr (std::is_same_v<T, BranchTruthy>) {
                pending.push_back(data.if_true);
                pending.push_back(data.if_false);
            }
        }, terminator->data);
    }

    std::unordered_map<BlockId, std::set<BlockId>> predecessors;
    for (BlockId block : reachable) predecessors.emplace(block, std::set<BlockId>{});
    for (BlockId source : reachable) {
        const auto found = block_indices.find(source);
        if (found == block_indices.end()) continue;
        const auto& terminator = function.blocks[found->second].terminator;
        if (!terminator) continue;
        const auto add_predecessor = [&](BlockId target) {
            const auto target_predecessors = predecessors.find(target);
            if (target_predecessors != predecessors.end())
                target_predecessors->second.insert(source);
        };
        std::visit([&](const auto& data) {
            using T = std::decay_t<decltype(data)>;
            if constexpr (std::is_same_v<T, Branch>) {
                add_predecessor(data.target);
            } else if constexpr (std::is_same_v<T, BranchTruthy>) {
                add_predecessor(data.if_true);
                add_predecessor(data.if_false);
            }
        }, terminator->data);
    }

    std::unordered_map<BlockId, BlockId> remapped_ids;
    BlockId next_id = 0;
    for (const BasicBlock& block : function.blocks) {
        if (reachable.count(block.id) != 0)
            remapped_ids.emplace(block.id, next_id++);
    }

    std::vector<BasicBlock> retained;
    retained.reserve(reachable.size());
    for (BasicBlock& block : function.blocks) {
        if (reachable.count(block.id) == 0) {
            ++rewrites;
            changed = true;
            continue;
        }

        for (Instruction& instruction : block.instructions) {
            if (auto* phi = std::get_if<Phi>(&instruction.data)) {
                const auto block_predecessors = predecessors.find(block.id);
                const std::size_t incoming_before = phi->incoming.size();
                phi->incoming.erase(
                    std::remove_if(phi->incoming.begin(), phi->incoming.end(),
                                   [&](const auto& incoming) {
                                       return block_predecessors == predecessors.end() ||
                                              block_predecessors->second.count(
                                                  incoming.first) == 0;
                                   }),
                    phi->incoming.end());
                const std::size_t removed = incoming_before - phi->incoming.size();
                rewrites += removed;
                changed |= removed != 0;
                for (auto& incoming : phi->incoming)
                    incoming.first = remapped_ids.at(incoming.first);
            }
        }

        if (block.terminator) {
            std::visit([&](auto& data) {
                using T = std::decay_t<decltype(data)>;
                if constexpr (std::is_same_v<T, Branch>) {
                    data.target = remapped_ids.at(data.target);
                } else if constexpr (std::is_same_v<T, BranchTruthy>) {
                    data.if_true = remapped_ids.at(data.if_true);
                    data.if_false = remapped_ids.at(data.if_false);
                }
            }, block.terminator->data);
        }
        block.id = remapped_ids.at(block.id);
        retained.push_back(std::move(block));
    }
    function.blocks = std::move(retained);
    return changed;
}

bool eliminate_dead_code(Function& function, std::size_t& rewrites) {
    bool changed = false;
    bool iteration_changed;
    do {
        std::unordered_map<TemporaryId, std::size_t> uses;
        const auto count_use = [&](Value value) {
            ++uses[value.id];
        };
        for (const BasicBlock& block : function.blocks) {
            for (const Instruction& instruction : block.instructions) {
                std::visit([&](const auto& data) {
                    using T = std::decay_t<decltype(data)>;
                    if constexpr (std::is_same_v<T, StoreVariable>) {
                        count_use(data.source);
                    } else if constexpr (std::is_same_v<T, UnaryOperation> ||
                                         std::is_same_v<T, Truthiness>) {
                        count_use(data.operand);
                    } else if constexpr (std::is_same_v<T, BinaryOperation>) {
                        count_use(data.left);
                        count_use(data.right);
                    } else if constexpr (std::is_same_v<T, Call>) {
                        count_use(data.callee);
                        for (Value argument : data.arguments) count_use(argument);
                    } else if constexpr (std::is_same_v<T, MakeList>) {
                        for (Value element : data.elements) count_use(element);
                    } else if constexpr (std::is_same_v<T, IndexGet>) {
                        count_use(data.list);
                        count_use(data.index);
                    } else if constexpr (std::is_same_v<T, IndexSet>) {
                        count_use(data.list);
                        count_use(data.index);
                        count_use(data.source);
                    } else if constexpr (std::is_same_v<T, Phi>) {
                        for (const auto& incoming : data.incoming)
                            count_use(incoming.second);
                    }
                }, instruction.data);
            }
            if (!block.terminator) continue;
            std::visit([&](const auto& data) {
                using T = std::decay_t<decltype(data)>;
                if constexpr (std::is_same_v<T, Return>) {
                    if (data.value) count_use(*data.value);
                } else if constexpr (std::is_same_v<T, BranchTruthy>) {
                    count_use(data.condition);
                }
            }, block.terminator->data);
        }

        iteration_changed = false;
        for (BasicBlock& block : function.blocks) {
            auto instruction = block.instructions.begin();
            while (instruction != block.instructions.end()) {
                const auto result = std::visit(
                    [](const auto& data) -> std::optional<Value> {
                        using T = std::decay_t<decltype(data)>;
                        if constexpr (std::is_same_v<T, StoreVariable> ||
                                      std::is_same_v<T, IndexSet>)
                            return std::nullopt;
                        else
                            return data.result;
                    },
                    instruction->data);
                const bool eligible = std::visit(
                    [](const auto& data) {
                        using T = std::decay_t<decltype(data)>;
                        return std::is_same_v<T, Constant> ||
                               std::is_same_v<T, MakeFunction> ||
                               std::is_same_v<T, Phi>;
                    },
                    instruction->data);
                if (result && eligible && uses[result->id] == 0) {
                    instruction = block.instructions.erase(instruction);
                    ++rewrites;
                    iteration_changed = true;
                } else {
                    ++instruction;
                }
            }
        }
        changed |= iteration_changed;
    } while (iteration_changed);
    return changed;
}

struct SsaDefinition {
    Value value;
    BlockId block = 0;
    std::size_t instruction = 0;
    bool is_phi = false;
};

struct PhiControlFlow {
    std::map<BlockId, std::set<BlockId>> predecessors;
    std::map<BlockId, std::set<BlockId>> dominators;
};

PhiControlFlow phi_control_flow(const Function& function) {
    PhiControlFlow result;
    std::map<BlockId, std::set<BlockId>> successors;
    for (const BasicBlock& block : function.blocks) {
        result.predecessors.emplace(block.id, std::set<BlockId>{});
        successors.emplace(block.id, std::set<BlockId>{});
    }

    for (const BasicBlock& block : function.blocks) {
        if (!block.terminator) continue;
        const auto add_edge = [&](BlockId target) {
            if (successors.count(target) == 0) return;
            successors[block.id].insert(target);
            result.predecessors[target].insert(block.id);
        };
        std::visit([&](const auto& data) {
            using T = std::decay_t<decltype(data)>;
            if constexpr (std::is_same_v<T, Branch>) {
                add_edge(data.target);
            } else if constexpr (std::is_same_v<T, BranchTruthy>) {
                add_edge(data.if_true);
                add_edge(data.if_false);
            }
        }, block.terminator->data);
    }

    std::set<BlockId> all_blocks;
    for (const BasicBlock& block : function.blocks) all_blocks.insert(block.id);
    std::set<BlockId> reachable;
    if (all_blocks.count(0) != 0) {
        std::vector<BlockId> pending{0};
        while (!pending.empty()) {
            const BlockId current = pending.back();
            pending.pop_back();
            if (!reachable.insert(current).second) continue;
            const auto found = successors.find(current);
            if (found != successors.end())
                pending.insert(pending.end(), found->second.begin(), found->second.end());
        }
    }

    for (BlockId block : all_blocks) {
        if (block == 0 || reachable.count(block) == 0)
            result.dominators.emplace(block, std::set<BlockId>{block});
        else
            result.dominators.emplace(block, reachable);
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (BlockId block : reachable) {
            if (block == 0) continue;
            std::set<BlockId> next;
            bool first = true;
            for (BlockId predecessor : result.predecessors.at(block)) {
                if (reachable.count(predecessor) == 0) continue;
                if (first) {
                    next = result.dominators.at(predecessor);
                    first = false;
                } else {
                    std::set<BlockId> intersection;
                    std::set_intersection(
                        next.begin(), next.end(),
                        result.dominators.at(predecessor).begin(),
                        result.dominators.at(predecessor).end(),
                        std::inserter(intersection, intersection.end()));
                    next = std::move(intersection);
                }
            }
            if (first) next.clear();
            next.insert(block);
            if (next != result.dominators.at(block)) {
                result.dominators[block] = std::move(next);
                changed = true;
            }
        }
    }
    return result;
}

std::unordered_map<TemporaryId, SsaDefinition> ssa_definitions(
    const Function& function) {
    std::unordered_map<TemporaryId, SsaDefinition> definitions;
    for (const BasicBlock& block : function.blocks) {
        for (std::size_t index = 0; index < block.instructions.size(); ++index) {
            const Instruction& instruction = block.instructions[index];
            const auto result = std::visit(
                [](const auto& data) -> std::optional<Value> {
                    using T = std::decay_t<decltype(data)>;
                    if constexpr (std::is_same_v<T, StoreVariable> ||
                                  std::is_same_v<T, IndexSet>)
                        return std::nullopt;
                    else
                        return data.result;
                },
                instruction.data);
            if (!result) continue;
            definitions.emplace(result->id,
                                SsaDefinition{*result, block.id, index,
                                              std::holds_alternative<Phi>(
                                                  instruction.data)});
        }
    }
    return definitions;
}

bool definition_dominates(
    const SsaDefinition& definition, BlockId use_block, std::size_t use_index,
    const PhiControlFlow& control_flow) {
    if (definition.block == use_block)
        return definition.instruction < use_index;
    const auto dominators = control_flow.dominators.find(use_block);
    return dominators != control_flow.dominators.end() &&
           dominators->second.count(definition.block) != 0;
}

bool definition_dominates_edge(
    const SsaDefinition& definition, BlockId predecessor,
    const Function& function, const PhiControlFlow& control_flow) {
    const auto block = std::find_if(
        function.blocks.begin(), function.blocks.end(),
        [predecessor](const BasicBlock& candidate) {
            return candidate.id == predecessor;
        });
    if (block == function.blocks.end()) return false;
    return definition_dominates(definition, predecessor,
                                 block->instructions.size(), control_flow);
}

std::optional<Value> trivial_phi_replacement(
    const Function& function, const BasicBlock& block, std::size_t instruction_index,
    const Phi& phi,
    const std::unordered_map<TemporaryId, SsaDefinition>& definitions,
    const PhiControlFlow& control_flow) {
    if (phi.incoming.empty()) return std::nullopt;
    const auto predecessors = control_flow.predecessors.find(block.id);
    if (predecessors == control_flow.predecessors.end() ||
        predecessors->second.size() != phi.incoming.size())
        return std::nullopt;

    std::set<BlockId> seen_predecessors;
    std::optional<Value> replacement;
    for (const auto& [predecessor, incoming] : phi.incoming) {
        if (!seen_predecessors.insert(predecessor).second ||
            predecessors->second.count(predecessor) == 0 ||
            incoming.type != phi.result.type)
            return std::nullopt;

        const auto definition = definitions.find(incoming.id);
        if (definition == definitions.end() ||
            definition->second.value.type != incoming.type ||
            !definition_dominates_edge(definition->second, predecessor,
                                       function, control_flow))
            return std::nullopt;

        if (incoming.id == phi.result.id) continue;
        if (!replacement) {
            replacement = incoming;
        } else if (replacement->id != incoming.id ||
                   replacement->type != incoming.type) {
            return std::nullopt;
        }
    }

    if (seen_predecessors != predecessors->second || !replacement)
        return std::nullopt;

    const auto definition = definitions.find(replacement->id);
    if (definition == definitions.end() || definition->second.is_phi ||
        definition->second.value.type != replacement->type ||
        !definition_dominates(definition->second, block.id, instruction_index,
                              control_flow))
        return std::nullopt;
    return replacement;
}

void replace_value_uses(Function& function, Value from, Value to) {
    const auto replace = [&](Value& value) {
        if (value.id == from.id) value = to;
    };
    for (BasicBlock& block : function.blocks) {
        for (Instruction& instruction : block.instructions) {
            std::visit([&](auto& data) {
                using T = std::decay_t<decltype(data)>;
                if constexpr (std::is_same_v<T, StoreVariable>) {
                    replace(data.source);
                } else if constexpr (std::is_same_v<T, UnaryOperation> ||
                                     std::is_same_v<T, Truthiness>) {
                    replace(data.operand);
                } else if constexpr (std::is_same_v<T, BinaryOperation>) {
                    replace(data.left);
                    replace(data.right);
                } else if constexpr (std::is_same_v<T, Call>) {
                    replace(data.callee);
                    for (Value& argument : data.arguments) replace(argument);
                } else if constexpr (std::is_same_v<T, MakeList>) {
                    for (Value& element : data.elements) replace(element);
                } else if constexpr (std::is_same_v<T, IndexGet>) {
                    replace(data.list);
                    replace(data.index);
                } else if constexpr (std::is_same_v<T, IndexSet>) {
                    replace(data.list);
                    replace(data.index);
                    replace(data.source);
                } else if constexpr (std::is_same_v<T, Phi>) {
                    for (auto& incoming : data.incoming) replace(incoming.second);
                }
            }, instruction.data);
        }
        if (!block.terminator) continue;
        std::visit([&](auto& data) {
            using T = std::decay_t<decltype(data)>;
            if constexpr (std::is_same_v<T, Return>) {
                if (data.value) replace(*data.value);
            } else if constexpr (std::is_same_v<T, BranchTruthy>) {
                replace(data.condition);
            }
        }, block.terminator->data);
    }
}

bool eliminate_trivial_phis(Function& function, std::size_t& rewrites) {
    if (function.blocks.empty()) return false;
    const PhiControlFlow control_flow = phi_control_flow(function);
    bool changed = false;
    while (true) {
        const auto definitions = ssa_definitions(function);
        bool removed = false;
        for (BasicBlock& block : function.blocks) {
            for (std::size_t index = 0; index < block.instructions.size(); ++index) {
                auto* phi = std::get_if<Phi>(&block.instructions[index].data);
                if (!phi) continue;
                const auto replacement = trivial_phi_replacement(
                    function, block, index, *phi, definitions, control_flow);
                if (!replacement) continue;

                const Value result = phi->result;
                replace_value_uses(function, result, *replacement);
                block.instructions.erase(block.instructions.begin() +
                                         static_cast<std::ptrdiff_t>(index));
                ++rewrites;
                changed = true;
                removed = true;
                break;
            }
            if (removed) break;
        }
        if (!removed) return changed;
    }
}

void verify_or_throw(const Module& module, const std::string& failure_prefix) {
    const auto diagnostics = verify(module);
    if (!diagnostics.empty())
        throw std::runtime_error(failure_prefix + ": " +
                                 format_diagnostic(diagnostics.front()));
}

} // namespace

bool OptimizationReport::changed() const noexcept {
    for (const PassResult& pass : passes)
        if (pass.changed) return true;
    return false;
}

void PassManager::add(std::unique_ptr<OptimizationPass> pass) {
    if (!pass) throw std::invalid_argument("optimizer pass cannot be null");
    passes_.push_back(std::move(pass));
}

OptimizationReport PassManager::run(Module& module) {
    OptimizationReport report;
    report.passes.reserve(passes_.size());
    constexpr std::size_t iteration_limit = 64;
    if (passes_.empty()) {
        verify_or_throw(module, "optimized IR verification failed");
        return report;
    }

    for (std::size_t iteration = 0; iteration < iteration_limit; ++iteration) {
        bool iteration_changed = false;
        for (std::size_t index = 0; index < passes_.size(); ++index) {
            PassResult result = passes_[index]->run(module);
            const bool pass_changed = result.changed;
            const std::string pass_name = result.name;
            if (iteration == 0) {
                report.passes.push_back(std::move(result));
            } else {
                PassResult& accumulated = report.passes[index];
                accumulated.changed |= result.changed;
                accumulated.rewrites += result.rewrites;
            }
            iteration_changed |= pass_changed;
            verify_or_throw(module, "optimized IR verification failed after pass '" +
                                        pass_name + "'");
        }
        if (!iteration_changed) return report;
    }
    throw std::runtime_error("IR optimization pipeline did not converge");
}

OptimizationReport PassManager::run_verified(Module& module) {
    verify_or_throw(module, "IR verification failed before optimization");
    return run(module);
}

PassResult ConstantFoldingPass::run(Module& module) {
    PassResult result{"constant-folding"};
    for (Function& function : module.functions)
        result.changed |= fold_function(function, result.rewrites);
    return result;
}

PassResult ConstantPropagationPass::run(Module& module) {
    PassResult result{"constant-propagation"};
    for (Function& function : module.functions)
        result.changed |= propagate_function(function, result.rewrites);
    return result;
}

PassResult ControlFlowConstantPropagationPass::run(Module& module) {
    PassResult result{"control-flow-constant-propagation"};
    for (Function& function : module.functions)
        result.changed |=
            propagate_control_flow_constants(function, result.rewrites);
    return result;
}

PassResult ControlFlowSimplificationPass::run(Module& module) {
    PassResult result{"control-flow-simplification"};
    for (Function& function : module.functions)
        result.changed |= simplify_control_flow(function, result.rewrites);
    return result;
}

PassResult TrivialPhiEliminationPass::run(Module& module) {
    PassResult result{"trivial-phi-elimination"};
    for (Function& function : module.functions)
        result.changed |= eliminate_trivial_phis(function, result.rewrites);
    return result;
}

PassResult DeadCodeEliminationPass::run(Module& module) {
    PassResult result{"dead-code-elimination"};
    for (Function& function : module.functions)
        result.changed |= eliminate_dead_code(function, result.rewrites);
    return result;
}

PassManager make_optimization_pipeline() {
    PassManager manager;
    manager.add(std::make_unique<ConstantFoldingPass>());
    manager.add(std::make_unique<ConstantPropagationPass>());
    manager.add(std::make_unique<ControlFlowSimplificationPass>());
    manager.add(std::make_unique<ControlFlowConstantPropagationPass>());
    manager.add(std::make_unique<TrivialPhiEliminationPass>());
    manager.add(std::make_unique<DeadCodeEliminationPass>());
    return manager;
}

} // namespace rolang::ir
