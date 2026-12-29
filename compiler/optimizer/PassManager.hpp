#pragma once

#include "Pass.hpp"
#include <memory>
#include <vector>

namespace sph {

class CompileProfiler;

class PassManager {
public:
    explicit PassManager(OptimizationLevel level = OptimizationLevel::O0)
        : m_level(level) {}

    void addFunctionPass(std::unique_ptr<FunctionPass> pass);
    void addModulePass(std::unique_ptr<ModulePass> pass);
    void addPostModulePass(std::unique_ptr<ModulePass> pass);

    [[nodiscard]] OptimizationLevel getLevel() const noexcept { return m_level; }
    void setLevel(OptimizationLevel level) noexcept { m_level = level; }

    [[nodiscard]] bool isVerifyEachPass() const noexcept { return m_verifyEachPass; }
    void setVerifyEachPass(bool verify) noexcept { m_verifyEachPass = verify; }
    void setProfiler(CompileProfiler* profiler) noexcept { m_profiler = profiler; }
    [[nodiscard]] bool hasVerificationErrors() const noexcept { return m_verificationFailed; }

    bool run(IRModule& module);

    [[nodiscard]] static PassManager createForLevel(OptimizationLevel level);

private:
    OptimizationLevel m_level;
#ifndef NDEBUG
    bool m_verifyEachPass{true};
#else
    bool m_verifyEachPass{false};
#endif
    bool m_verificationFailed{false};
    CompileProfiler* m_profiler{nullptr};
    std::vector<std::unique_ptr<FunctionPass>> m_functionPasses;
    std::vector<std::unique_ptr<ModulePass>> m_modulePasses;
    std::vector<std::unique_ptr<ModulePass>> m_postModulePasses;
};

} // namespace sph

