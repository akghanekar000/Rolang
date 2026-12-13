#include "ir_pipeline.hpp"

#include "ir_optimizer.hpp"
#include "ir_verifier.hpp"
#include "semantic/semantic_analyzer.hpp"

#include <exception>
#include <string>
#include <utility>

namespace rolang::ir {
namespace {

std::string format_semantic_diagnostic(
    const semantics::Diagnostic& diagnostic) {
    return diagnostic.location.source_name + ":" +
           std::to_string(diagnostic.location.line) + ":" +
           std::to_string(diagnostic.location.column) + ": semantic error[" +
           semantics::diagnostic_code_name(diagnostic.code) + "]: " +
           diagnostic.message;
}

void append_semantic_diagnostics(const semantics::AnalysisResult& analysis,
                                 std::vector<std::string>& output) {
    for (const auto& diagnostic : analysis.diagnostics) {
        output.push_back(format_semantic_diagnostic(diagnostic));
        for (const auto& related : diagnostic.related) {
            output.push_back(related.location.source_name + ":" +
                             std::to_string(related.location.line) + ":" +
                             std::to_string(related.location.column) +
                             ": note: " + related.message);
        }
    }
}

PreparationResult reject(std::string diagnostic) {
    PreparationResult result;
    result.diagnostics.push_back(std::move(diagnostic));
    return result;
}

} // namespace

PreparationResult prepare_module(Module module, bool optimize) {
    if (optimize) {
        try {
            PassManager manager = make_optimization_pipeline();
            (void)manager.run_verified(module);
        } catch (const std::exception& error) {
            return reject(std::string("error: ") + error.what());
        }
    } else {
        const auto diagnostics = verify(module);
        if (!diagnostics.empty()) {
            PreparationResult result;
            result.diagnostics.reserve(diagnostics.size());
            for (const VerificationDiagnostic& diagnostic : diagnostics)
                result.diagnostics.push_back(format_diagnostic(diagnostic));
            return result;
        }
    }

    PreparationResult result;
    result.module = std::move(module);
    return result;
}

PreparationResult prepare_source(const std::string& source,
                                 const std::string& source_name,
                                 bool optimize) {
    Node tree;
    try {
        tree = parse(tokenize(source));
    } catch (const std::exception& error) {
        return reject(std::string("error: ") + error.what());
    }

    semantics::AnalysisOptions options;
    options.source_name = source_name;
    semantics::AnalysisResult analysis;
    try {
        analysis = semantics::SemanticAnalyzer{}.analyze(tree, options);
    } catch (const std::exception& error) {
        return reject(std::string("error: ") + error.what());
    }
    if (analysis.has_errors()) {
        PreparationResult result;
        append_semantic_diagnostics(analysis, result.diagnostics);
        return result;
    }

    Module module;
    try {
        module = lower(tree, analysis, source_name);
    } catch (const std::exception& error) {
        return reject(std::string("error: ") + error.what());
    }
    return prepare_module(std::move(module), optimize);
}

} // namespace rolang::ir
