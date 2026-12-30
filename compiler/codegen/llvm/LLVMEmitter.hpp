#pragma once

#include "compiler/ir/IRModule.hpp"
#include "compiler/target/Target.hpp"
#include <iosfwd>
#include <string>
#include <unordered_map>

namespace sph {

class LLVMEmitter {
public:
    explicit LLVMEmitter(std::ostream& out) : m_out(out) {}

    void setTarget(const Target& target) noexcept { m_target = target; }
    [[nodiscard]] const Target& getTarget() const noexcept { return m_target; }

    void setDebugInfo(bool enable) noexcept { m_debugInfo = enable; }
    [[nodiscard]] bool isDebugInfo() const noexcept { return m_debugInfo; }

    void emit(const IRModule& module);

    [[nodiscard]] static std::string mapType(const Type& type);
    [[nodiscard]] static std::string mapValueType(const Type& type);
    [[nodiscard]] static bool isAggregateType(const Type& type) noexcept;
    [[nodiscard]] static size_t getAggregateByteSize(const Type& type) noexcept;
    [[nodiscard]] std::string formatValue(const IRValue& val) const;

private:
    void emitFunction(const IRFunction& fn);
    void emitBasicBlock(const IRBasicBlock& bb, const std::vector<std::string>* entryPreallocas = nullptr);
    void emitInstruction(const IRInstruction& inst);

    std::ostream& m_out;
    Target m_target;
    bool m_debugInfo = false;
    bool m_currentFnSret = false;
    size_t m_currentFnSretSize = 0;
    size_t m_castTmpCounter = 0;
    std::unordered_map<std::string, std::string> m_stringLabels;
};

} // namespace sph

