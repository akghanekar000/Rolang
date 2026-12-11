#include "ir/ir_optimizer.hpp"

#include "backend.hpp"
#include "ir/ir_verifier.hpp"

#include <optional>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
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
                    if constexpr (std::is_same_v<T, StoreVariable>)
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
    for (std::size_t iteration = 0; iteration < iteration_limit; ++iteration) {
        bool iteration_changed = false;
        for (std::size_t index = 0; index < passes_.size(); ++index) {
            PassResult result = passes_[index]->run(module);
            const bool pass_changed = result.changed;
            if (iteration == 0) {
                report.passes.push_back(std::move(result));
            } else {
                PassResult& accumulated = report.passes[index];
                accumulated.changed |= result.changed;
                accumulated.rewrites += result.rewrites;
            }
            iteration_changed |= pass_changed;
        }
        const auto diagnostics = verify(module);
        if (!diagnostics.empty())
            throw std::runtime_error("optimized IR verification failed: " +
                                     format_diagnostic(diagnostics.front()));
        if (!iteration_changed) return report;
    }
    throw std::runtime_error("IR optimization pipeline did not converge");
}

OptimizationReport PassManager::run_verified(Module& module) {
    const auto before = verify(module);
    if (!before.empty())
        throw std::runtime_error("IR verification failed before optimization: " +
                                 format_diagnostic(before.front()));
    OptimizationReport report = run(module);
    const auto after = verify(module);
    if (!after.empty())
        throw std::runtime_error("optimized IR verification failed: " +
                                 format_diagnostic(after.front()));
    return report;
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

PassManager make_optimization_pipeline() {
    PassManager manager;
    manager.add(std::make_unique<ConstantFoldingPass>());
    manager.add(std::make_unique<ConstantPropagationPass>());
    return manager;
}

} // namespace rolang::ir
