#include "ir/ir_interpreter.hpp"

#include "backend.hpp"
#include "ir/ir_verifier.hpp"

#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace rolang::ir {
namespace {

struct Callable {
    explicit Callable(FunctionId target)
        : function(target), operation_identity(std::make_shared<rolang::Function>()) {}

    FunctionId function;
    std::shared_ptr<rolang::Function> operation_identity;
};

struct BuiltinPrint {};
struct BuiltinLen {};
struct BuiltinAppend {};
using RuntimeValue = std::variant<std::monostate, std::int64_t, double, bool,
                                  std::string, std::shared_ptr<List>,
                                  std::shared_ptr<Callable>, BuiltinPrint,
                                  BuiltinLen, BuiltinAppend>;
using VariableStorage = std::unordered_map<std::string, RuntimeValue>;
using TemporaryStorage = std::unordered_map<TemporaryId, RuntimeValue>;

} // namespace

struct Interpreter::Impl {
    explicit Impl(InterpreterOptions interpreter_options)
        : options(std::move(interpreter_options)) {}

    InterpreterOptions options;
    const Module* module = nullptr;
    std::size_t steps = 0;
    std::vector<std::string> printed_output;
    VariableStorage globals;

    rolang::Value to_backend(const RuntimeValue& value) {
        return std::visit([&](const auto& item) -> rolang::Value {
            using T = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<T, std::monostate>) {
                return rolang::Value::null();
            } else if constexpr (std::is_same_v<T, std::int64_t>) {
                return rolang::Value::int64(item);
            } else if constexpr (std::is_same_v<T, double>) {
                return rolang::Value::float64(item);
            } else if constexpr (std::is_same_v<T, bool>) {
                return rolang::Value::boolean(item);
            } else if constexpr (std::is_same_v<T, std::string>) {
                return rolang::Value::string(item);
            } else if constexpr (std::is_same_v<T, std::shared_ptr<List>>) {
                return rolang::Value::list(item);
            } else if constexpr (std::is_same_v<T, std::shared_ptr<Callable>>) {
                if (!item) throw std::runtime_error("function value is invalid");
                return rolang::Value::function(item->operation_identity);
            } else if constexpr (std::is_same_v<T, BuiltinPrint>) {
                return rolang::Value::builtin_print();
            } else if constexpr (std::is_same_v<T, BuiltinLen>) {
                return rolang::Value::builtin_len();
            } else {
                return rolang::Value::builtin_append();
            }
        }, value);
    }

    RuntimeValue from_backend(const rolang::Value& value) const {
        switch (value.type()) {
            case rolang::ValueType::Null:
                return std::monostate{};
            case rolang::ValueType::Int64:
                return *value.get_int64();
            case rolang::ValueType::Float64:
                return *value.get_float64();
            case rolang::ValueType::Boolean:
                return *value.get_boolean();
            case rolang::ValueType::String:
                return *value.get_string();
            case rolang::ValueType::List:
                return *value.get_list();
            case rolang::ValueType::Function:
                throw std::runtime_error("runtime operation returned an unsupported callable value");
            case rolang::ValueType::BuiltinFunction:
                switch (value.get_builtin()->kind) {
                    case rolang::BuiltinKind::Print: return BuiltinPrint{};
                    case rolang::BuiltinKind::Len: return BuiltinLen{};
                    case rolang::BuiltinKind::Append: return BuiltinAppend{};
                }
                throw std::runtime_error("runtime operation returned an unknown builtin");
        }
        throw std::runtime_error("runtime operation returned an unknown value type");
    }

    RuntimeValue constant(const ConstantValue& value) const {
        return std::visit([](const auto& item) -> RuntimeValue {
            using T = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<T, std::monostate>) return std::monostate{};
            else return item;
        }, value);
    }

    RuntimeValue read_temporary(const TemporaryStorage& temporaries, Value value) const {
        const auto found = temporaries.find(value.id);
        if (found == temporaries.end())
            throw std::runtime_error("temporary %" + std::to_string(value.id) +
                                     " has no runtime value");
        return found->second;
    }

    void write_temporary(TemporaryStorage& temporaries, Value result, RuntimeValue value) {
        temporaries[result.id] = std::move(value);
    }

    bool truthy(const RuntimeValue& value) {
        return rolang::ValueOperations::truthy(to_backend(value));
    }

    std::string display(const RuntimeValue& value) {
        return rolang::ValueOperations::display(to_backend(value));
    }

    std::string runtime_context(const Function& function, const BasicBlock& block,
                                const Instruction& instruction, std::size_t index) const {
        return "IR runtime error in function @" + function.name + "#" +
               std::to_string(function.id) + " bb" + std::to_string(block.id) +
               " instruction " + std::to_string(index) + " (" +
               std::to_string(instruction.source.line) + ":" +
               std::to_string(instruction.source.column) + "): ";
    }

    std::string terminator_context(const Function& function, const BasicBlock& block,
                                   const Terminator& terminator) const {
        return "IR runtime error in function @" + function.name + "#" +
               std::to_string(function.id) + " bb" + std::to_string(block.id) +
               " terminator (" + std::to_string(terminator.source.line) + ":" +
               std::to_string(terminator.source.column) + "): ";
    }

    void tick() {
        if (++steps > options.instruction_limit)
            throw std::runtime_error("execution limit exceeded");
    }

    RuntimeValue invoke(FunctionId function_id, const std::vector<RuntimeValue>& arguments,
                        std::size_t call_depth, bool module_entry = false) {
        if (!module || function_id >= module->functions.size() ||
            module->functions[function_id].id != function_id)
            throw std::runtime_error("invalid IR function target #" +
                                     std::to_string(function_id));
        const Function& function = module->functions[function_id];
        if (function.module_entry != module_entry)
            throw std::runtime_error("invalid attempt to invoke module-entry function as a user function");
        if (arguments.size() != function.parameters.size())
            throw std::runtime_error(function.name + "() takes " +
                                     std::to_string(function.parameters.size()) +
                                     " argument(s), got " +
                                     std::to_string(arguments.size()));

        VariableStorage locals;
        for (std::size_t i = 0; i < arguments.size(); ++i)
            locals.emplace(function.parameters[i], arguments[i]);
        TemporaryStorage temporaries;
        BlockId current_block = 0;
        std::optional<BlockId> previous_block;

        while (true) {
            if (current_block >= function.blocks.size() ||
                function.blocks[current_block].id != current_block) {
                throw std::runtime_error("IR runtime error in function @" + function.name +
                                         "#" + std::to_string(function.id) + " bb" +
                                         std::to_string(current_block) +
                                         ": invalid block target");
            }
            const BasicBlock& block = function.blocks[current_block];
            TemporaryStorage phi_inputs;
            if (previous_block) {
                for (const Instruction& instruction : block.instructions) {
                    const auto* phi = std::get_if<Phi>(&instruction.data);
                    if (!phi) continue;
                    const auto incoming = std::find_if(
                        phi->incoming.begin(), phi->incoming.end(),
                        [&](const auto& value) {
                            return value.first == *previous_block;
                        });
                    if (incoming == phi->incoming.end()) continue;
                    const auto value = temporaries.find(incoming->second.id);
                    if (value != temporaries.end())
                        phi_inputs.emplace(value->first, value->second);
                }
            }
            for (std::size_t index = 0; index < block.instructions.size(); ++index) {
                const Instruction& instruction = block.instructions[index];
                try {
                    tick();
                    execute_instruction(function, instruction, locals,
                                        temporaries, phi_inputs,
                                        previous_block, call_depth);
                } catch (const std::exception& error) {
                    throw std::runtime_error(runtime_context(function, block, instruction, index) +
                                             error.what());
                }
            }
            if (!block.terminator)
                throw std::runtime_error("IR runtime error in function @" + function.name +
                                         "#" + std::to_string(function.id) + " bb" +
                                         std::to_string(block.id) +
                                         ": basic block has no terminator");

            const Terminator& terminator = *block.terminator;
            try {
                tick();
                std::optional<RuntimeValue> returned;
                bool did_return = false;
                BlockId next_block = current_block;
                std::visit([&](const auto& data) {
                    using T = std::decay_t<decltype(data)>;
                    if constexpr (std::is_same_v<T, Return>) {
                        returned = data.value
                                       ? read_temporary(temporaries, *data.value)
                                       : RuntimeValue{std::monostate{}};
                        did_return = true;
                    } else if constexpr (std::is_same_v<T, Branch>) {
                        next_block = data.target;
                    } else if constexpr (std::is_same_v<T, BranchTruthy>) {
                        next_block = truthy(read_temporary(temporaries, data.condition))
                                         ? data.if_true : data.if_false;
                    } else if constexpr (std::is_same_v<T, Unreachable>) {
                        throw std::runtime_error("entered unreachable IR block");
                    }
                }, terminator.data);
                if (did_return) return *returned;
                previous_block = current_block;
                current_block = next_block;
            } catch (const std::exception& error) {
                throw std::runtime_error(terminator_context(function, block, terminator) +
                                         error.what());
            }
        }
    }

    void execute_instruction(const Function& function, const Instruction& instruction,
                             VariableStorage& locals, TemporaryStorage& temporaries,
                             const TemporaryStorage& phi_inputs,
                             std::optional<BlockId> previous_block, std::size_t call_depth) {
        std::visit([&](const auto& data) {
            using T = std::decay_t<decltype(data)>;
            if constexpr (std::is_same_v<T, Constant>) {
                write_temporary(temporaries, data.result, constant(data.value));
            } else if constexpr (std::is_same_v<T, LoadVariable>) {
                if (const auto local = locals.find(data.name); local != locals.end()) {
                    write_temporary(temporaries, data.result, local->second);
                } else if (const auto global = globals.find(data.name); global != globals.end()) {
                    write_temporary(temporaries, data.result, global->second);
                } else if (data.name == "print") {
                    write_temporary(temporaries, data.result, BuiltinPrint{});
                } else if (data.name == "len") {
                    write_temporary(temporaries, data.result, BuiltinLen{});
                } else if (data.name == "append") {
                    write_temporary(temporaries, data.result, BuiltinAppend{});
                } else {
                    throw std::runtime_error("undefined name '" + data.name + "'");
                }
            } else if constexpr (std::is_same_v<T, StoreVariable>) {
                RuntimeValue source = read_temporary(temporaries, data.source);
                if (function.module_entry) globals[data.name] = std::move(source);
                else locals[data.name] = std::move(source);
            } else if constexpr (std::is_same_v<T, UnaryOperation>) {
                const auto result = rolang::ValueOperations::unary(
                    data.op, to_backend(read_temporary(temporaries, data.operand)));
                write_temporary(temporaries, data.result, from_backend(result));
            } else if constexpr (std::is_same_v<T, BinaryOperation>) {
                const auto left = to_backend(read_temporary(temporaries, data.left));
                const auto right = to_backend(read_temporary(temporaries, data.right));
                const auto result = rolang::ValueOperations::binary(data.op, left, right);
                write_temporary(temporaries, data.result, from_backend(result));
            } else if constexpr (std::is_same_v<T, Call>) {
                const RuntimeValue callee = read_temporary(temporaries, data.callee);
                std::vector<RuntimeValue> arguments;
                arguments.reserve(data.arguments.size());
                for (Value argument : data.arguments)
                    arguments.push_back(read_temporary(temporaries, argument));

                if (std::holds_alternative<BuiltinPrint>(callee)) {
                    std::string line;
                    for (std::size_t i = 0; i < arguments.size(); ++i) {
                        if (i != 0) line += ' ';
                        line += display(arguments[i]);
                    }
                    if (options.show_output) std::cout << line << '\n';
                    printed_output.push_back(std::move(line));
                    write_temporary(temporaries, data.result, std::monostate{});
                } else if (std::holds_alternative<BuiltinLen>(callee)) {
                    if (arguments.size() != 1)
                        throw std::runtime_error("len() takes 1 argument, got " +
                                                 std::to_string(arguments.size()));
                    write_temporary(temporaries, data.result,
                                    from_backend(rolang::ValueOperations::list_length(
                                        to_backend(arguments[0]))));
                } else if (std::holds_alternative<BuiltinAppend>(callee)) {
                    if (arguments.size() != 2)
                        throw std::runtime_error("append() takes 2 arguments, got " +
                                                 std::to_string(arguments.size()));
                    write_temporary(temporaries, data.result,
                                    from_backend(rolang::ValueOperations::list_append(
                                        to_backend(arguments[0]),
                                        to_backend(arguments[1]))));
                } else if (const auto* target =
                               std::get_if<std::shared_ptr<Callable>>(&callee)) {
                    if (!*target) throw std::runtime_error("function value is invalid");
                    if (call_depth >= options.recursion_limit)
                        throw std::runtime_error("maximum call depth exceeded");
                    write_temporary(temporaries, data.result,
                                    invoke((*target)->function, arguments, call_depth + 1));
                } else {
                    throw std::runtime_error("object is not callable");
                }
            } else if constexpr (std::is_same_v<T, MakeFunction>) {
                if (data.function >= module->functions.size())
                    throw std::runtime_error("invalid IR function target #" +
                                             std::to_string(data.function));
                if (module->functions[data.function].module_entry)
                    throw std::runtime_error("cannot create a callable for the module entry");
                write_temporary(temporaries, data.result,
                                std::make_shared<Callable>(data.function));
            } else if constexpr (std::is_same_v<T, MakeList>) {
                std::vector<rolang::Value> elements;
                elements.reserve(data.elements.size());
                for (Value element : data.elements)
                    elements.push_back(to_backend(read_temporary(temporaries, element)));
                write_temporary(temporaries, data.result,
                                from_backend(rolang::Value::list(std::move(elements))));
            } else if constexpr (std::is_same_v<T, IndexGet>) {
                write_temporary(temporaries, data.result,
                                from_backend(rolang::ValueOperations::list_get(
                                    to_backend(read_temporary(temporaries, data.list)),
                                    to_backend(read_temporary(temporaries, data.index)))));
            } else if constexpr (std::is_same_v<T, IndexSet>) {
                rolang::ValueOperations::list_set(
                    to_backend(read_temporary(temporaries, data.list)),
                    to_backend(read_temporary(temporaries, data.index)),
                    to_backend(read_temporary(temporaries, data.source)));
            } else if constexpr (std::is_same_v<T, Truthiness>) {
                write_temporary(temporaries, data.result,
                                rolang::ValueOperations::truthy(
                                    to_backend(read_temporary(temporaries, data.operand))));
            } else if constexpr (std::is_same_v<T, Phi>) {
                if (!previous_block)
                    throw std::runtime_error("phi instruction has no predecessor block");
                const auto incoming = std::find_if(
                    data.incoming.begin(), data.incoming.end(),
                    [&](const auto& value) { return value.first == *previous_block; });
                if (incoming == data.incoming.end())
                    throw std::runtime_error("phi has no value for predecessor bb" +
                                             std::to_string(*previous_block));
                write_temporary(temporaries, data.result,
                                read_temporary(phi_inputs, incoming->second));
            }
        }, instruction.data);
    }
};

Interpreter::Interpreter(InterpreterOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

Interpreter::~Interpreter() = default;
Interpreter::Interpreter(Interpreter&&) noexcept = default;
Interpreter& Interpreter::operator=(Interpreter&&) noexcept = default;

void Interpreter::run(const Module& module) {
    impl_->module = &module;
    impl_->steps = 0;
    impl_->printed_output.clear();
    impl_->globals.clear();

    const auto diagnostics = verify(module);
    if (!diagnostics.empty())
        throw std::runtime_error("IR verification failed: " +
                                 format_diagnostic(diagnostics.front()));
    (void)impl_->invoke(module.entry, {}, 0, true);
}

const std::vector<std::string>& Interpreter::output() const noexcept {
    return impl_->printed_output;
}

} // namespace rolang::ir
