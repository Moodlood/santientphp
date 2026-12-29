#include "PassManager.hpp"
#include "Dominance.hpp"
#include "AlgebraicSimplificationPass.hpp"
#include "ArcRcElisionPass.hpp"
#include "BoundsCheckEliminationPass.hpp"
#include "CommonSubexpressionEliminationPass.hpp"
#include "ConstantFoldingPass.hpp"
#include "ControlFlowOptimizationPass.hpp"
#include "CriticalEdgeSplittingPass.hpp"
#include "DeadCodeEliminationPass.hpp"
#include "DeadStoreEliminationPass.hpp"
#include "EscapeAnalysisPass.hpp"
#include "FunctionInliningPass.hpp"
#include "GVNPass.hpp"
#include "GlobalDCEPass.hpp"
#include "LoopInvariantCodeMotionPass.hpp"
#include "LoopUnrollPass.hpp"
#include "LoopVectorizePass.hpp"
#include "Mem2RegPass.hpp"
#include "SROAPass.hpp"
#include "StoreToLoadForwardingPass.hpp"
#include "StrengthReductionPass.hpp"
#include "StringConcatOptPass.hpp"
#include "TailCallPass.hpp"

#include "compiler/ir/IRVerifier.hpp"
#include "compiler/profiler/CompileProfiler.hpp"
#include <iostream>

namespace sph {

void PassManager::addFunctionPass(std::unique_ptr<FunctionPass> pass) {
    if (pass) m_functionPasses.push_back(std::move(pass));
}

void PassManager::addModulePass(std::unique_ptr<ModulePass> pass) {
    if (pass) m_modulePasses.push_back(std::move(pass));
}

void PassManager::addPostModulePass(std::unique_ptr<ModulePass> pass) {
    if (pass) m_postModulePasses.push_back(std::move(pass));
}

PassManager PassManager::createForLevel(OptimizationLevel level) {
    PassManager pm(level);

    if (level == OptimizationLevel::O0) {
        return pm;
    }

    if (level == OptimizationLevel::O1) {
        pm.addModulePass(std::make_unique<GlobalDCEPass>());
        pm.addFunctionPass(std::make_unique<CriticalEdgeSplittingPass>());
        pm.addFunctionPass(std::make_unique<Mem2RegPass>());
        pm.addFunctionPass(std::make_unique<StoreToLoadForwardingPass>());
        pm.addFunctionPass(std::make_unique<EscapeAnalysisPass>());
        pm.addFunctionPass(std::make_unique<SROAPass>());
        pm.addFunctionPass(std::make_unique<ConstantFoldingPass>());
        pm.addFunctionPass(std::make_unique<BoundsCheckEliminationPass>());
        pm.addFunctionPass(std::make_unique<AlgebraicSimplificationPass>());
        pm.addFunctionPass(std::make_unique<ArcRcElisionPass>());
        pm.addFunctionPass(std::make_unique<StrengthReductionPass>());
        pm.addFunctionPass(std::make_unique<TailCallPass>());
        pm.addFunctionPass(std::make_unique<DeadStoreEliminationPass>());
        pm.addFunctionPass(std::make_unique<DeadCodeEliminationPass>());
        return pm;
    }

    if (level == OptimizationLevel::O2 || level == OptimizationLevel::Os) {
        pm.addModulePass(std::make_unique<GlobalDCEPass>());
        pm.addFunctionPass(std::make_unique<CriticalEdgeSplittingPass>());
        pm.addFunctionPass(std::make_unique<Mem2RegPass>());
        pm.addFunctionPass(std::make_unique<StoreToLoadForwardingPass>());
        pm.addFunctionPass(std::make_unique<EscapeAnalysisPass>());
        pm.addFunctionPass(std::make_unique<SROAPass>());
        pm.addFunctionPass(std::make_unique<ConstantFoldingPass>());
        pm.addFunctionPass(std::make_unique<BoundsCheckEliminationPass>());
        pm.addFunctionPass(std::make_unique<AlgebraicSimplificationPass>());
        pm.addFunctionPass(std::make_unique<GVNPass>());
        pm.addFunctionPass(std::make_unique<CommonSubexpressionEliminationPass>());
        pm.addFunctionPass(std::make_unique<LoopInvariantCodeMotionPass>());
        pm.addFunctionPass(std::make_unique<StringConcatOptPass>());
        pm.addFunctionPass(std::make_unique<ArcRcElisionPass>());
        pm.addFunctionPass(std::make_unique<StrengthReductionPass>());
        pm.addFunctionPass(std::make_unique<ControlFlowOptimizationPass>());
        pm.addFunctionPass(std::make_unique<TailCallPass>());
        pm.addFunctionPass(std::make_unique<DeadStoreEliminationPass>());
        pm.addFunctionPass(std::make_unique<DeadCodeEliminationPass>());
        pm.addPostModulePass(std::make_unique<GlobalDCEPass>());
        return pm;
    }

    if (level == OptimizationLevel::Oz) {
        // Size-constrained: no inlining, maximum dead store and dead code removal
        pm.addModulePass(std::make_unique<GlobalDCEPass>());
        pm.addFunctionPass(std::make_unique<CriticalEdgeSplittingPass>());
        pm.addFunctionPass(std::make_unique<Mem2RegPass>());
        pm.addFunctionPass(std::make_unique<StoreToLoadForwardingPass>());
        pm.addFunctionPass(std::make_unique<EscapeAnalysisPass>());
        pm.addFunctionPass(std::make_unique<SROAPass>());
        pm.addFunctionPass(std::make_unique<ConstantFoldingPass>());
        pm.addFunctionPass(std::make_unique<BoundsCheckEliminationPass>());
        pm.addFunctionPass(std::make_unique<GVNPass>());
        pm.addFunctionPass(std::make_unique<CommonSubexpressionEliminationPass>());
        pm.addFunctionPass(std::make_unique<StringConcatOptPass>());
        pm.addFunctionPass(std::make_unique<ArcRcElisionPass>());
        pm.addFunctionPass(std::make_unique<ControlFlowOptimizationPass>());
        pm.addFunctionPass(std::make_unique<TailCallPass>());
        pm.addFunctionPass(std::make_unique<DeadStoreEliminationPass>());
        pm.addFunctionPass(std::make_unique<DeadCodeEliminationPass>());
        pm.addPostModulePass(std::make_unique<GlobalDCEPass>());
        return pm;
    }

    if (level == OptimizationLevel::O3) {
        pm.addModulePass(std::make_unique<GlobalDCEPass>());
        pm.addModulePass(std::make_unique<FunctionInliningPass>(16));
        pm.addModulePass(std::make_unique<GlobalDCEPass>());
        pm.addFunctionPass(std::make_unique<CriticalEdgeSplittingPass>());
        pm.addFunctionPass(std::make_unique<Mem2RegPass>());
        pm.addFunctionPass(std::make_unique<StoreToLoadForwardingPass>());
        pm.addFunctionPass(std::make_unique<EscapeAnalysisPass>());
        pm.addFunctionPass(std::make_unique<SROAPass>());
        pm.addFunctionPass(std::make_unique<ConstantFoldingPass>());
        pm.addFunctionPass(std::make_unique<BoundsCheckEliminationPass>());
        pm.addFunctionPass(std::make_unique<AlgebraicSimplificationPass>());
        pm.addFunctionPass(std::make_unique<GVNPass>());
        pm.addFunctionPass(std::make_unique<CommonSubexpressionEliminationPass>());
        pm.addFunctionPass(std::make_unique<LoopInvariantCodeMotionPass>());
        pm.addFunctionPass(std::make_unique<StringConcatOptPass>());
        pm.addFunctionPass(std::make_unique<ArcRcElisionPass>());
        pm.addFunctionPass(std::make_unique<DeadStoreEliminationPass>());
        pm.addFunctionPass(std::make_unique<DeadCodeEliminationPass>());
        pm.addFunctionPass(std::make_unique<StrengthReductionPass>());
        pm.addFunctionPass(std::make_unique<LoopVectorizePass>());
        pm.addFunctionPass(std::make_unique<LoopUnrollPass>(4));
        pm.addFunctionPass(std::make_unique<ControlFlowOptimizationPass>());
        pm.addFunctionPass(std::make_unique<TailCallPass>());
        pm.addFunctionPass(std::make_unique<DeadStoreEliminationPass>());
        pm.addFunctionPass(std::make_unique<DeadCodeEliminationPass>());
        pm.addPostModulePass(std::make_unique<GlobalDCEPass>());
        return pm;
    }

    return pm;
}

bool PassManager::run(IRModule& module) {
    m_verificationFailed = false;
    if (m_level == OptimizationLevel::O0 && m_functionPasses.empty() &&
        m_modulePasses.empty() && m_postModulePasses.empty()) {
        return false;
    }

    auto verifyModuleAfterPass = [&](std::string_view passName) -> bool {
        if (!m_verifyEachPass) return true;
        std::vector<std::string> verifierErrors;
        IRVerifier verifier;
        if (!verifier.verify(module, verifierErrors)) {
            m_verificationFailed = true;
            std::cerr << "[PassManager Error] IR verification failed after pass '" << passName
                      << "' on module (" << verifierErrors.size() << " errors):\n";
            for (const auto& err : verifierErrors) {
                std::cerr << "  - " << err << "\n";
            }
            return false;
        }
        return true;
    };

    auto verifyFunctionAfterPass = [&](std::string_view passName, const IRFunction& fn) -> bool {
        if (!m_verifyEachPass) return true;
        std::vector<std::string> verifierErrors;
        IRVerifier verifier;
        if (!verifier.verify(fn, verifierErrors)) {
            m_verificationFailed = true;
            std::cerr << "[PassManager Error] IR verification failed after pass '" << passName
                      << "' on function '@" << fn.getName() << "' (" << verifierErrors.size()
                      << " errors):\n";
            for (const auto& err : verifierErrors) {
                std::cerr << "  - " << err << "\n";
            }
            return false;
        }
        return true;
    };

    bool anyChanged = false;

    auto syncParents = [&]() {
        for (auto& fn : module.getFunctions()) {
            if (!fn || fn->isDeclaration()) continue;
            for (auto& bb : fn->getBlocks()) {
                if (!bb) continue;
                for (auto& inst : bb->getInstructions()) {
                    if (inst) inst->setParent(bb.get());
                }
            }
            fn->invalidateDefUse();
        }
    };
    syncParents();

    // Run module passes
    for (auto& mp : m_modulePasses) {
        {
            ScopedProfileStage stage(m_profiler, std::string("Opt:") + std::string(mp->getName()));
            if (mp->runOnModule(module)) {
                anyChanged = true;
                syncParents();
            }
        }
        if (!verifyModuleAfterPass(mp->getName())) {
            return anyChanged;
        }
    }

    // Run function passes iteratively with per-function fixed-point convergence tracking
    size_t maxIterations = (m_level >= OptimizationLevel::O2) ? 8 : 1;
    std::vector<bool> fnActive(module.getFunctions().size(), true);

    for (size_t iter = 0; iter < maxIterations; ++iter) {
        bool iterChanged = false;
        auto& funcs = module.getFunctions();
        if (fnActive.size() != funcs.size()) {
            fnActive.assign(funcs.size(), true);
        }
        std::vector<bool> fnNextActive(funcs.size(), false);
        for (size_t fi = 0; fi < funcs.size(); ++fi) {
            auto& fn = funcs[fi];
            if (!fn || fn->isDeclaration() || !fnActive[fi]) continue;
            bool fnModified = false;
            for (auto& fp : m_functionPasses) {
                {
                    ScopedProfileStage stage(m_profiler, std::string("Opt:") + std::string(fp->getName()));
                    if (fp->runOnFunction(*fn)) {
                        iterChanged = true;
                        fnModified = true;
                        anyChanged = true;
                        for (auto& bb : fn->getBlocks()) {
                            if (!bb) continue;
                            for (auto& inst : bb->getInstructions()) {
                                if (inst) inst->setParent(bb.get());
                            }
                        }
                        fn->invalidateDefUse();
                    }
                }
                if (!verifyFunctionAfterPass(fp->getName(), *fn)) {
                    return anyChanged;
                }
            }
            if (fnModified) {
                fnNextActive[fi] = true;
            }
        }
        fnActive = std::move(fnNextActive);
        if (!iterChanged) break;
    }

    syncParents();

    // Run post-optimization module passes (e.g., GlobalDCE after inlining and DCE)
    for (auto& mp : m_postModulePasses) {
        {
            ScopedProfileStage stage(m_profiler, std::string("Opt:") + std::string(mp->getName()));
            if (mp->runOnModule(module)) {
                anyChanged = true;
                syncParents();
            }
        }
        if (!verifyModuleAfterPass(mp->getName())) {
            clearCachedDominance();
            return anyChanged;
        }
    }

    clearCachedDominance();
    return anyChanged;
}

} // namespace sph

