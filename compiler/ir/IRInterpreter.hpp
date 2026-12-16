#pragma once

#include "IRModule.hpp"
#include <cstdint>
#include <string>

namespace sph {

struct IRInterpreterOptions {
    uint64_t maxSteps = 500000;
    size_t maxCallDepth = 64;
    size_t maxMemoryBytes = 4 * 1024 * 1024;
    std::string entryFunction = "main";
};

struct IRInterpreterResult {
    bool success = false;
    bool nativeOnly = false;
    bool timedOut = false;
    int64_t exitCode = 0;
    uint64_t stepsExecuted = 0;
    std::string stdoutText;
    std::string errorMessage;
};

/**
 * Sandboxed in-memory interpreter for verified SPHIR modules.
 * Executes static, systems, SIMD, and dynamic PHP compatibility IR directly
 * in-process (including WebAssembly builds) under strict step and memory bounds.
 */
class IRInterpreter {
public:
    explicit IRInterpreter(IRInterpreterOptions options = {}) noexcept
        : m_options(std::move(options)) {}

    [[nodiscard]] IRInterpreterResult execute(const IRModule& module);

private:
    IRInterpreterOptions m_options;
};

} // namespace sph

