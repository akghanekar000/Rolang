#pragma once

#include "ir.hpp"

#include <memory>
#include <string>
#include <vector>

namespace rolang::ir {

struct PassResult {
    std::string name;
    bool changed = false;
    std::size_t rewrites = 0;
};

struct OptimizationReport {
    std::vector<PassResult> passes;

    bool changed() const noexcept;
};

class OptimizationPass {
public:
    virtual ~OptimizationPass() = default;
    virtual PassResult run(Module& module) = 0;
};

class PassManager {
public:
    void add(std::unique_ptr<OptimizationPass> pass);
    OptimizationReport run(Module& module);
    OptimizationReport run_verified(Module& module);

private:
    std::vector<std::unique_ptr<OptimizationPass>> passes_;
};

class ConstantFoldingPass final : public OptimizationPass {
public:
    PassResult run(Module& module) override;
};

class ConstantPropagationPass final : public OptimizationPass {
public:
    PassResult run(Module& module) override;
};

class ControlFlowConstantPropagationPass final : public OptimizationPass {
public:
    PassResult run(Module& module) override;
};

class ControlFlowSimplificationPass final : public OptimizationPass {
public:
    PassResult run(Module& module) override;
};

class TrivialPhiEliminationPass final : public OptimizationPass {
public:
    PassResult run(Module& module) override;
};

class DeadCodeEliminationPass final : public OptimizationPass {
public:
    PassResult run(Module& module) override;
};

PassManager make_optimization_pipeline();

} // namespace rolang::ir
