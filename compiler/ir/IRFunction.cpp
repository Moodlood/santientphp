#include "IRFunction.hpp"
#include "compiler/optimizer/Dominance.hpp"
#include <atomic>

namespace sph {

namespace {
std::atomic<uint64_t> g_nextIRFunctionInstanceId{1};
} // namespace

const std::vector<IRInstruction*> IRFunction::s_emptyUsers;

IRFunction::IRFunction(std::string name, std::shared_ptr<Type> returnType,
                       std::vector<std::shared_ptr<IRParameter>> params)
    : m_name(std::move(name)),
      m_returnType(std::move(returnType)),
      m_parameters(std::move(params)),
      m_instanceId(g_nextIRFunctionInstanceId.fetch_add(1, std::memory_order_relaxed)) {}

IRFunction::~IRFunction() {
    invalidateCachedDominanceFor(*this);
    for (auto& wphi : m_trackedPhis) {
        if (auto phi = wphi.lock()) {
            phi->clearIncoming();
        }
    }
    m_trackedPhis.clear();
    for (auto& bb : m_blocks) {
        if (!bb) continue;
        for (auto& inst : bb->getInstructions()) {
            if (inst && inst->getOpcode() == IROpcode::Phi) {
                static_cast<PhiInst*>(inst.get())->clearIncoming();
            }
        }
    }
    m_defUseUsers.clear();
    m_defUseCounts.clear();
    m_parameters.clear();
    m_blocks.clear();
}

IRBasicBlock* IRFunction::createBlock(const std::string& nameHint) {
    std::string uniqueName = nameHint;
    if (nameHint != "entry") {
        uniqueName += "." + std::to_string(m_blockCounter++);
    }

    auto bb = std::make_unique<IRBasicBlock>(std::move(uniqueName), this);
    IRBasicBlock* ptr = bb.get();
    m_blocks.push_back(std::move(bb));
    m_defUseValid = false;
    return ptr;
}

IRBasicBlock* IRFunction::getEntryBlock() const noexcept {
    if (m_blocks.empty()) return nullptr;
    return m_blocks.front().get();
}

void IRFunction::ensureDefUse() const {
    if (m_defUseValid) return;
    m_defUseUsers.clear();
    m_defUseCounts.clear();
    for (const auto& bb : m_blocks) {
        if (!bb) continue;
        for (const auto& inst : bb->getInstructions()) {
            if (!inst) continue;
            for (const IRValue* op : getInstructionOperands(*inst)) {
                if (!op) continue;
                m_defUseCounts[op]++;
                auto& list = m_defUseUsers[op];
                if (list.empty() || list.back() != inst.get()) {
                    list.push_back(inst.get());
                }
            }
        }
    }
    m_defUseValid = true;
}

const std::vector<IRInstruction*>& IRFunction::getUsers(const IRValue* val) const {
    if (!val) return s_emptyUsers;
    ensureDefUse();
    auto it = m_defUseUsers.find(val);
    return (it != m_defUseUsers.end()) ? it->second : s_emptyUsers;
}

size_t IRFunction::getUseCount(const IRValue* val) const {
    if (!val) return 0;
    ensureDefUse();
    auto it = m_defUseCounts.find(val);
    return (it != m_defUseCounts.end()) ? it->second : 0;
}

bool IRFunction::hasSingleUse(const IRValue* val) const {
    return getUseCount(val) == 1;
}

bool IRFunction::replaceAllUsesWith(const IRValue* oldVal, const std::shared_ptr<IRValue>& newVal) {
    if (!oldVal || !newVal || oldVal == newVal.get()) return false;
    auto usersCopy = getUsers(oldVal);
    if (usersCopy.empty()) return false;
    bool changed = false;
    for (IRInstruction* user : usersCopy) {
        if (user && user != oldVal) {
            if (replaceOperandInInstruction(*user, oldVal, newVal)) {
                changed = true;
            }
        }
    }
    if (changed) {
        m_defUseValid = false;
    }
    return changed;
}

} // namespace sph

