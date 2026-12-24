#include "DeadStoreEliminationPass.hpp"
#include "compiler/ir/IRBasicBlock.hpp"
#include "compiler/ir/IRFunction.hpp"
#include "compiler/ir/IRInstruction.hpp"
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace sph {

namespace {

const IRValue* unwrapBasePtr(const IRValue* val) {
    const IRValue* base = val;
    std::unordered_set<const IRValue*> visited;
    while (base && base->isInstruction() && visited.insert(base).second) {
        auto op = static_cast<const IRInstruction*>(base)->getOpcode();
        if (op == IROpcode::GetFieldPtr) {
            base = static_cast<const GetFieldPtrInst*>(base)->getBasePtr().get();
        } else if (op == IROpcode::GetElementPtr) {
            base = static_cast<const GetElementPtrInst*>(base)->getBasePtr().get();
        } else if (op == IROpcode::AddressOf) {
            base = static_cast<const AddressOfInst*>(base)->getTarget().get();
        } else if (op == IROpcode::Cast) {
            base = static_cast<const CastInst*>(base)->getOperand().get();
        } else {
            break;
        }
    }
    return base;
}

void markPtrChain(const IRValue* val, std::unordered_set<const IRValue*>& out) {
    const IRValue* cur = val;
    while (cur && out.insert(cur).second) {
        if (!cur->isInstruction()) break;
        auto op = static_cast<const IRInstruction*>(cur)->getOpcode();
        if (op == IROpcode::GetFieldPtr) {
            cur = static_cast<const GetFieldPtrInst*>(cur)->getBasePtr().get();
        } else if (op == IROpcode::GetElementPtr) {
            cur = static_cast<const GetElementPtrInst*>(cur)->getBasePtr().get();
        } else if (op == IROpcode::AddressOf) {
            cur = static_cast<const AddressOfInst*>(cur)->getTarget().get();
        } else if (op == IROpcode::Cast) {
            cur = static_cast<const CastInst*>(cur)->getOperand().get();
        } else if (op == IROpcode::Phi) {
            auto* phi = static_cast<const PhiInst*>(cur);
            for (const auto& inc : phi->getIncoming()) {
                if (inc.second) markPtrChain(inc.second.get(), out);
            }
            break;
        } else {
            break;
        }
    }
}

} // namespace

bool DeadStoreEliminationPass::runOnFunction(IRFunction& fn) {
    bool changed = false;

    // Phase 1: Identify local Allocas that are never read and never escape
    std::unordered_set<const IRValue*> allAllocas;
    std::unordered_set<const IRValue*> readOrEscapedAllocas;

    for (const auto& bb : fn.getBlocks()) {
        if (!bb) continue;
        for (const auto& inst : bb->getInstructions()) {
            if (!inst) continue;
            if (inst->getOpcode() == IROpcode::Alloca) {
                allAllocas.insert(inst.get());
            }
            if (auto* load = dynamic_cast<const LoadInst*>(inst.get())) {
                if (load->getPointer()) {
                    markPtrChain(load->getPointer().get(), readOrEscapedAllocas);
                }
            }
            if (auto* gfp = dynamic_cast<const GetFieldPtrInst*>(inst.get())) {
                if (gfp->getBasePtr()) markPtrChain(gfp->getBasePtr().get(), readOrEscapedAllocas);
            }
            if (auto* gep = dynamic_cast<const GetElementPtrInst*>(inst.get())) {
                if (gep->getBasePtr()) markPtrChain(gep->getBasePtr().get(), readOrEscapedAllocas);
            }
            if (auto* addrOf = dynamic_cast<const AddressOfInst*>(inst.get())) {
                if (addrOf->getTarget()) markPtrChain(addrOf->getTarget().get(), readOrEscapedAllocas);
            }
            if (auto* cast = dynamic_cast<const CastInst*>(inst.get())) {
                if (cast->getOperand()) markPtrChain(cast->getOperand().get(), readOrEscapedAllocas);
            }
            if (auto* phi = dynamic_cast<const PhiInst*>(inst.get())) {
                for (const auto& inc : phi->getIncoming()) {
                    if (inc.second) markPtrChain(inc.second.get(), readOrEscapedAllocas);
                }
            }
            if (auto* call = dynamic_cast<const CallInst*>(inst.get())) {
                for (const auto& arg : call->getArgs()) {
                    if (arg) {
                        markPtrChain(arg.get(), readOrEscapedAllocas);
                    }
                }
            }
            if (auto* ret = dynamic_cast<const RetInst*>(inst.get())) {
                if (ret->hasValue() && ret->getValue()) {
                    markPtrChain(ret->getValue().get(), readOrEscapedAllocas);
                }
            }
            if (auto* store = dynamic_cast<const StoreInst*>(inst.get())) {
                if (store->getValue()) markPtrChain(store->getValue().get(), readOrEscapedAllocas);
            } else if (inst->getOpcode() != IROpcode::Alloca &&
                       inst->getOpcode() != IROpcode::Store) {
                for (const IRValue* op : getInstructionOperands(*inst)) {
                    if (op) markPtrChain(op, readOrEscapedAllocas);
                }
            }
        }
    }

    std::unordered_set<const IRValue*> unreadAllocas;
    for (const auto* alc : allAllocas) {
        if (!readOrEscapedAllocas.count(alc)) {
            unreadAllocas.insert(alc);
        }
    }

    // Phase 2: Eliminate dead stores across blocks
    for (auto& bb : fn.getBlocks()) {
        if (!bb) continue;
        auto& insts = bb->getInstructions();
        std::unordered_set<size_t> deadStoreIndices;
        std::unordered_map<const IRValue*, size_t> activeStoreToPtr;

        for (size_t i = 0; i < insts.size(); ++i) {
            auto* inst = insts[i].get();
            if (!inst) continue;

            if (auto* store = dynamic_cast<StoreInst*>(inst)) {
                const auto* ptr = store->getPointer() ? store->getPointer().get() : nullptr;
                if (!ptr) continue;

                // If pointer is an unread local alloca, store is dead
                const IRValue* base = unwrapBasePtr(ptr);
                if (unreadAllocas.count(ptr) || (base && unreadAllocas.count(base))) {
                    deadStoreIndices.insert(i);
                    continue;
                }

                // If another store to same pointer happened without intervening read/call
                auto it = activeStoreToPtr.find(ptr);
                if (it != activeStoreToPtr.end()) {
                    deadStoreIndices.insert(it->second);
                    activeStoreToPtr.erase(it);
                }
                // Invalidate aliasing entries on indirect or partial stores
                for (auto sit = activeStoreToPtr.begin(); sit != activeStoreToPtr.end(); ) {
                    const IRValue* sBase = unwrapBasePtr(sit->first);
                    bool sameBase = (base && sBase && base == sBase);
                    bool anyNonAlloca = (!dynamic_cast<const AllocaInst*>(base) || !dynamic_cast<const AllocaInst*>(sBase));
                    bool eitherEscaped = ((base && readOrEscapedAllocas.count(base)) || (sBase && readOrEscapedAllocas.count(sBase)));
                    if (sameBase || (anyNonAlloca && eitherEscaped) ||
                        (!dynamic_cast<const AllocaInst*>(base) && !dynamic_cast<const AllocaInst*>(sBase))) {
                        sit = activeStoreToPtr.erase(sit);
                    } else {
                        ++sit;
                    }
                }
                activeStoreToPtr[ptr] = i;
            } else if (auto* load = dynamic_cast<LoadInst*>(inst)) {
                if (load->getPointer()) {
                    const IRValue* loadPtr = load->getPointer().get();
                    const IRValue* loadBase = unwrapBasePtr(loadPtr);
                    for (auto sit = activeStoreToPtr.begin(); sit != activeStoreToPtr.end(); ) {
                        const IRValue* sBase = unwrapBasePtr(sit->first);
                        bool samePtr = (sit->first == loadPtr);
                        bool sameBase = (loadBase && sBase && loadBase == sBase);
                        bool mayAliasUnknown = (!dynamic_cast<const AllocaInst*>(loadBase) || !dynamic_cast<const AllocaInst*>(sBase));
                        if (samePtr || sameBase || mayAliasUnknown) {
                            sit = activeStoreToPtr.erase(sit);
                        } else {
                            ++sit;
                        }
                    }
                }
            } else if (inst->getOpcode() == IROpcode::Call ||
                       inst->getOpcode() == IROpcode::RcRelease ||
                       inst->getOpcode() == IROpcode::ArcRelease ||
                       inst->getOpcode() == IROpcode::SetJmp) {
                activeStoreToPtr.clear();
            }
        }

        if (!deadStoreIndices.empty()) {
            std::vector<std::shared_ptr<IRInstruction>> remaining;
            remaining.reserve(insts.size() - deadStoreIndices.size());
            for (size_t i = 0; i < insts.size(); ++i) {
                if (!deadStoreIndices.count(i)) {
                    remaining.push_back(std::move(insts[i]));
                }
            }
            insts = std::move(remaining);
            changed = true;
        }
    }

    return changed;
}

} // namespace sph
