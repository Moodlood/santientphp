#pragma once

#include "LinearScanAllocator.hpp"
#include "compiler/ir/IRBasicBlock.hpp"
#include "compiler/ir/IRFunction.hpp"
#include "compiler/ir/IRInstruction.hpp"
#include "compiler/ir/IRModule.hpp"
#include "compiler/optimizer/Pass.hpp"
#include "compiler/target/Target.hpp"
#include <iosfwd>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace sph {

class X86_64CodeGen {
public:
    explicit X86_64CodeGen(std::ostream& out) : m_out(out), m_pOut(&out) {}

    void setTarget(const Target& target) noexcept { m_target = target; }
    [[nodiscard]] const Target& getTarget() const noexcept { return m_target; }

    void setDebugInfo(bool enable) noexcept { m_debugInfo = enable; }
    [[nodiscard]] bool isDebugInfo() const noexcept { return m_debugInfo; }

    void setOptimizationLevel(OptimizationLevel level) noexcept { m_optLevel = level; }
    [[nodiscard]] OptimizationLevel getOptimizationLevel() const noexcept { return m_optLevel; }

    void generate(const IRModule& module);

private:
    void generateFunction(const IRFunction& fn);
    void generateBasicBlock(const IRBasicBlock& bb, const IRFunction& fn, const IRBasicBlock* nextBlock);
    void generateInstruction(const IRInstruction& inst, const IRFunction& fn, const IRBasicBlock* nextBlock);

    // Calling Convention Helpers
    [[nodiscard]] bool isSysV() const noexcept {
        return m_target.getCallingConvention() == TargetCallingConvention::SysV64;
    }
    [[nodiscard]] bool isInternalFastCC(const IRFunction& fn) const noexcept {
        return fn.isInternal() || m_fastccFunctions.count(fn.getName()) > 0;
    }
    [[nodiscard]] size_t getMaxRegisterParams() const noexcept {
        return isSysV() ? 6 : 4;
    }
    [[nodiscard]] const char* getParamReg(size_t index) const noexcept;
    [[nodiscard]] const char* getFastCCParamReg(size_t index, bool fastCC) const noexcept;
    [[nodiscard]] std::string getReg32(const std::string& reg64) const;

    // Frame addressing helpers
    [[nodiscard]] std::string memRef(int32_t localOffset) const;
    [[nodiscard]] std::string argStackRef(int32_t rbpPlusOffset) const;

    // Helpers
    [[nodiscard]] static bool isAggregateType(const std::shared_ptr<Type>& type) noexcept;
    [[nodiscard]] static int32_t getAggregateByteSize(const std::shared_ptr<Type>& type) noexcept;
    int32_t getSlotOffset(const IRValue& val);
    void loadValueToReg(const IRValue& val, const std::string& reg);
    void storeRegToSlot(const std::string& reg, int32_t offset);
    void storeRegToValue(const std::string& reg, const IRValue& val);
    void loadFloatToXmm(const IRValue& val, const std::string& xmmReg);
    void storeXmmToFloat(const std::string& xmmReg, const IRValue& val);
    bool tryDirectRegisterFloatBinaryOp(const BinaryInst& binInst);
    bool tryEmitSimdIntrinsic(const CallInst& callInst);
    void emitMemoryCopy(const std::string& dstReg, const std::string& srcReg, int32_t byteSize);
    void emitCallArgs(const CallInst& callInst, bool isSret, int32_t dstOffset, bool calleeIsFastCC);
    bool tryEmitShrinkWrappedEntry(const IRFunction& fn,
                                   const IRBasicBlock*& outSkippedEarlyBb,
                                   const IRBasicBlock*& outSlowTargetBb);
    std::string materializeFoldedPtrOperand(const IRInstruction& ptrInst,
                                            const std::string& scratchBase,
                                            const std::string& scratchIdx);
    bool tryDirectRegisterBinaryOp(const BinaryInst& binInst);
    void emitParallelPhiCopies(const IRBasicBlock& target, const IRBasicBlock& fromBlock);
    std::string getLabel(const IRBasicBlock& bb, const IRFunction& fn) const;
    void emitEpilogue(const IRFunction& fn);
    void emitDwarfDebugInfo(const IRModule& module);

    struct DebugVarInfo {
        std::string name;
        std::shared_ptr<Type> type;
        bool isParam = false;
        bool inReg = false;
        int32_t frameOffset = 0;
        int dwarfReg = -1;
        uint32_t declFile = 1;
        uint32_t declLine = 0;
    };
    struct DebugFunctionInfo {
        std::string name;
        std::string endLabel;
        uint32_t declFile = 1;
        uint32_t declLine = 0;
        std::shared_ptr<Type> returnType;
        std::vector<DebugVarInfo> vars;
    };

    std::ostream& m_out;
    std::ostream* m_pOut;
    Target m_target;
    OptimizationLevel m_optLevel = OptimizationLevel::O0;
    bool m_useFramePointer = true;
    int32_t m_rspAllocSize = 0;
    size_t m_calleePushCount = 0;
    std::unique_ptr<LinearScanAllocator> m_lsra;
    std::unordered_map<const IRValue*, int32_t> m_slots;
    std::unordered_map<std::string, std::string> m_stringLabels;
    std::unordered_set<std::string> m_fastccFunctions;
    std::unordered_set<const IRValue*> m_foldedPtrs;
    std::vector<std::string> m_usedCalleeSaved;
    std::unordered_map<std::string, int32_t> m_calleeSavedSlots;
    std::vector<std::string> m_usedCalleeSavedXmm;
    std::unordered_map<std::string, int32_t> m_calleeSavedXmmSlots;
    int32_t m_currentOffset = 0;
    int32_t m_frameSize = 0;
    bool m_currentFnReturnsSret = false;
    int32_t m_currentFnSretSlot = 0;
    int32_t m_currentFnSretSize = 0;
    int32_t m_tcoScratchOffset = 0;
    bool m_debugInfo = false;
    bool m_emittedAnyLoc = false;
    size_t m_condEdgeCounter = 0;
    size_t m_castLabelCounter = 0;
    SourceLocation m_lastEmittedLoc;
    std::vector<DebugFunctionInfo> m_debugFunctions;
};

} // namespace sph

