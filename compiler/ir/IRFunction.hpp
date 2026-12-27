#pragma once

#include "IRBasicBlock.hpp"
#include "compiler/source/SourceLocation.hpp"
#include "compiler/types/Type.hpp"
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace sph {

class IRFunction {
public:
    IRFunction(std::string name, std::shared_ptr<Type> returnType,
               std::vector<std::shared_ptr<IRParameter>> params = {})
        : m_name(std::move(name)), m_returnType(std::move(returnType)),
          m_parameters(std::move(params)) {}
    ~IRFunction();

    [[nodiscard]] const std::string& getName() const noexcept { return m_name; }
    void setName(std::string name) noexcept { m_name = std::move(name); }
    [[nodiscard]] const std::shared_ptr<Type>& getReturnType() const noexcept { return m_returnType; }
    [[nodiscard]] const std::vector<std::shared_ptr<IRParameter>>& getParameters() const noexcept {
        return m_parameters;
    }

    [[nodiscard]] const std::vector<std::unique_ptr<IRBasicBlock>>& getBlocks() const noexcept {
        return m_blocks;
    }
    [[nodiscard]] std::vector<std::unique_ptr<IRBasicBlock>>& getBlocks() noexcept {
        invalidateDefUse();
        return m_blocks;
    }

    [[nodiscard]] const SourceLocation& getLocation() const noexcept { return m_loc; }
    void setLocation(SourceLocation loc) noexcept { m_loc = loc; }

    IRBasicBlock* createBlock(const std::string& nameHint = "bb");
    [[nodiscard]] IRBasicBlock* getEntryBlock() const noexcept;
    [[nodiscard]] bool isDeclaration() const noexcept { return m_blocks.empty(); }

    [[nodiscard]] bool isInternal() const noexcept { return m_isInternal; }
    void setInternal(bool internal) noexcept { m_isInternal = internal; }

    // O(1) lazy def-use cache
    [[nodiscard]] bool isDefUseValid() const noexcept { return m_defUseValid; }
    void invalidateDefUse() const noexcept { m_defUseValid = false; }
    void ensureDefUse() const;
    [[nodiscard]] const std::vector<IRInstruction*>& getUsers(const IRValue* val) const;
    [[nodiscard]] size_t getUseCount(const IRValue* val) const;
    [[nodiscard]] bool hasSingleUse(const IRValue* val) const;
    bool replaceAllUsesWith(const IRValue* oldVal, const std::shared_ptr<IRValue>& newVal);
    void trackPhi(const std::shared_ptr<PhiInst>& phi) {
        if (phi) m_trackedPhis.push_back(phi);
    }

private:
    std::string m_name;
    std::shared_ptr<Type> m_returnType;
    std::vector<std::shared_ptr<IRParameter>> m_parameters;
    std::vector<std::unique_ptr<IRBasicBlock>> m_blocks;
    std::vector<std::weak_ptr<PhiInst>> m_trackedPhis;
    size_t m_blockCounter = 0;
    SourceLocation m_loc;
    bool m_isInternal = false;

    mutable bool m_defUseValid = false;
    mutable std::unordered_map<const IRValue*, std::vector<IRInstruction*>> m_defUseUsers;
    mutable std::unordered_map<const IRValue*, size_t> m_defUseCounts;
    static const std::vector<IRInstruction*> s_emptyUsers;
};

} // namespace sph

