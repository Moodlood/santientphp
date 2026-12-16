#pragma once

#include "compiler/optimizer/Pass.hpp"
#include <cstdint>
#include <string>
#include <vector>

namespace sph {

struct PlaygroundDiagnostic {
    int line = 1;
    int column = 1;
    std::string severity = "error";
    std::string code;
    std::string message;
    std::string formatted;
};

struct PlaygroundRequest {
    std::string source;
    std::string filename = "playground.sph";
    OptimizationLevel optLevel = OptimizationLevel::O2;
    std::string targetTriple = "x86_64-linux";
    bool dynamicMode = false;
    bool runExecution = true;
    bool formatOnly = false;
    uint64_t maxSteps = 500000;
};

struct PlaygroundResult {
    bool compiled = false;
    bool executed = false;
    bool nativeOnly = false;
    bool timedOut = false;
    int64_t exitCode = 0;
    uint64_t stepsExecuted = 0;
    double compileMs = 0.0;
    double execMs = 0.0;
    std::string stdoutText;
    std::string executionNote;
    std::string x86Asm;
    std::string llvmIr;
    std::string sphirBefore;
    std::string sphirAfter;
    std::string astText;
    std::string formattedCode;
    std::vector<PlaygroundDiagnostic> diagnostics;
};

/**
 * Pure in-memory facade driving the full SantientPHP compiler pipeline
 * (Formatter, Lexer, Parser, SemanticAnalyzer, BorrowChecker, IRGenerator,
 * IRVerifier, PassManager, X86_64CodeGen, LLVMEmitter, and IRInterpreter).
 */
class PlaygroundEngine {
public:
    [[nodiscard]] static PlaygroundResult evaluate(const PlaygroundRequest& request);
    [[nodiscard]] static std::string evaluateJson(const std::string& requestJson);
};

} // namespace sph

