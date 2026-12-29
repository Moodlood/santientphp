#pragma once

#include "compiler/ir/IRBasicBlock.hpp"
#include "compiler/ir/IRFunction.hpp"
#include "compiler/ir/IRInstruction.hpp"
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace sph {

struct LiveInterval {
    const IRValue* value = nullptr;
    int start = 0;
    int end = 0;
    uint64_t spillCost = 10;
    std::string assignedReg;
    bool isSpilled = false;
};

class LinearScanAllocator {
public:
    LinearScanAllocator(const IRFunction& fn, bool isSysV);

    void allocate();

    [[nodiscard]] const std::string& getRegister(const IRValue* val) const;
    [[nodiscard]] bool hasRegister(const IRValue* val) const;
    [[nodiscard]] const std::string& getFloatRegister(const IRValue* val) const;
    [[nodiscard]] bool hasFloatRegister(const IRValue* val) const;
    [[nodiscard]] bool isSpilled(const IRValue* val) const;
    [[nodiscard]] const std::vector<std::string>& getUsedCalleeSavedRegs() const noexcept {
        return m_usedCalleeSaved;
    }
    [[nodiscard]] const std::vector<std::string>& getUsedCalleeSavedXmmRegs() const noexcept {
        return m_usedCalleeSavedXmm;
    }

private:
    void computeLiveIntervals();
    void runLinearScan();
    [[nodiscard]] bool valuesInterfere(const IRValue* a, const IRValue* b) const;

    const IRFunction& m_fn;
    bool m_isSysV;
    std::vector<LiveInterval> m_intervals;
    std::unordered_map<const IRValue*, size_t> m_intervalMap;
    std::unordered_map<const IRValue*, std::vector<const IRValue*>> m_coalescePrefs;
    std::unordered_map<const IRValue*, std::unordered_set<const IRValue*>> m_interference;
    std::unordered_set<const IRValue*> m_liveAcrossCall;
    std::unordered_map<const IRValue*, std::string> m_physRegs;
    std::unordered_map<const IRValue*, std::string> m_floatPhysRegs;
    std::unordered_set<const IRValue*> m_spilled;
    std::vector<std::string> m_usedCalleeSaved;
    std::vector<std::string> m_usedCalleeSavedXmm;
    std::string m_emptyStr;
};

} // namespace sph

