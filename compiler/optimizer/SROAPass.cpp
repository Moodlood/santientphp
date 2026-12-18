#include "SROAPass.hpp"
#include "Dominance.hpp"
#include "compiler/ir/IRBasicBlock.hpp"
#include "compiler/ir/IRInstruction.hpp"
#include "compiler/types/Type.hpp"
#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace sph {

namespace {

bool isPromotableScalarFieldType(const std::shared_ptr<Type>& t) {
    if (!t) return false;
    return t->isInteger() || t->isFloatingPoint() || t->isBoolean() ||
           t->isPointer() || t->isBox() || t->isRc() || t->isArc() ||
           t->isEnum();
}

} // namespace

bool SROAPass::runOnFunction(IRFunction& function) {
    if (function.getBlocks().empty()) return false;
    IRBasicBlock* entryBB = function.getEntryBlock();
    if (!entryBB) return false;

    std::vector<std::shared_ptr<AllocaInst>> candidates;
    for (const auto& inst : entryBB->getInstructions()) {
        if (!inst || inst->getOpcode() != IROpcode::Alloca) continue;
        auto allocaInst = std::static_pointer_cast<AllocaInst>(inst);
        const auto& allocTy = allocaInst->getAllocatedType();
        if (!allocTy || !allocTy->isStruct()) continue;
        auto st = std::static_pointer_cast<StructType>(allocTy);
        if (st->isPacked() || st->getMembers().empty()) continue;
        bool allScalar = true;
        for (const auto& m : st->getMembers()) {
            if (!isPromotableScalarFieldType(m.type)) {
                allScalar = false;
                break;
            }
        }
        if (allScalar) {
            candidates.push_back(std::move(allocaInst));
        }
    }

    if (candidates.empty()) return false;

    bool changed = false;

    for (const auto& structAlloca : candidates) {
        auto st = std::static_pointer_cast<StructType>(structAlloca->getAllocatedType());
        const size_t numFields = st->getMembers().size();

        std::unordered_set<const IRValue*> gepSet;
        std::vector<GetFieldPtrInst*> geps;
        bool safe = true;

        for (const auto& bb : function.getBlocks()) {
            if (!bb) continue;
            for (const auto& inst : bb->getInstructions()) {
                if (!inst || inst.get() == structAlloca.get()) continue;
                if (inst->getOpcode() == IROpcode::GetFieldPtr) {
                    auto* gfp = static_cast<GetFieldPtrInst*>(inst.get());
                    if (gfp->getBasePtr().get() == structAlloca.get()) {
                        if (gfp->getFieldIndex() >= numFields) {
                            safe = false;
                            break;
                        }
                        gepSet.insert(inst.get());
                        geps.push_back(gfp);
                        continue;
                    }
                }
                for (const auto* op : getInstructionOperands(*inst)) {
                    if (op == structAlloca.get()) {
                        safe = false;
                        break;
                    }
                }
                if (!safe) break;
            }
            if (!safe) break;
        }

        if (!safe || geps.empty()) continue;

        // Verify every use of every GEP is strictly a LoadInst(ptr) or StoreInst(val, ptr)
        for (const auto& bb : function.getBlocks()) {
            if (!bb) continue;
            for (const auto& inst : bb->getInstructions()) {
                if (!inst) continue;
                if (inst->getOpcode() == IROpcode::Load) {
                    const auto& ld = static_cast<const LoadInst&>(*inst);
                    if (ld.getPointer() && gepSet.count(ld.getPointer().get())) {
                        continue;
                    }
                } else if (inst->getOpcode() == IROpcode::Store) {
                    const auto& stInst = static_cast<const StoreInst&>(*inst);
                    if (stInst.getValue() && gepSet.count(stInst.getValue().get())) {
                        safe = false;
                        break;
                    }
                    if (stInst.getPointer() && gepSet.count(stInst.getPointer().get())) {
                        continue;
                    }
                }
                for (const auto* op : getInstructionOperands(*inst)) {
                    if (op && gepSet.count(op)) {
                        safe = false;
                        break;
                    }
                }
                if (!safe) break;
            }
            if (!safe) break;
        }

        if (!safe) continue;

        // Create scalar field allocas right before structAlloca in entryBB
        std::vector<std::shared_ptr<AllocaInst>> fieldAllocas(numFields);
        auto& entryInsts = entryBB->getInstructions();
        auto insertIt = std::find_if(entryInsts.begin(), entryInsts.end(),
                                     [&](const auto& i) { return i.get() == structAlloca.get(); });

        for (size_t f = 0; f < numFields; ++f) {
            const auto& m = st->getMembers()[f];
            auto fa = std::make_shared<AllocaInst>(m.type, structAlloca->getName() + ".f" + std::to_string(f));
            fa->setParent(entryBB);
            fieldAllocas[f] = fa;
            insertIt = entryInsts.insert(insertIt, fa);
            ++insertIt;
        }

        std::unordered_map<const IRValue*, std::shared_ptr<AllocaInst>> gepToField;
        for (auto* gfp : geps) {
            gepToField[gfp] = fieldAllocas[gfp->getFieldIndex()];
        }

        // Rewrite LoadInst/StoreInst pointers and remove dead GEPs + structAlloca
        for (auto& bb : function.getBlocks()) {
            if (!bb) continue;
            auto& insts = bb->getInstructions();
            for (auto& inst : insts) {
                if (!inst) continue;
                if (inst->getOpcode() == IROpcode::Load) {
                    auto& ld = static_cast<LoadInst&>(*inst);
                    if (ld.getPointer()) {
                        auto it = gepToField.find(ld.getPointer().get());
                        if (it != gepToField.end()) {
                            ld.setPointer(it->second);
                        }
                    }
                } else if (inst->getOpcode() == IROpcode::Store) {
                    auto& stInst = static_cast<StoreInst&>(*inst);
                    if (stInst.getPointer()) {
                        auto it = gepToField.find(stInst.getPointer().get());
                        if (it != gepToField.end()) {
                            stInst.setPointer(it->second);
                        }
                    }
                }
            }
            insts.erase(std::remove_if(insts.begin(), insts.end(),
                                       [&](const auto& inst) {
                                           return inst.get() == structAlloca.get() ||
                                                  (inst && gepSet.count(inst.get()) > 0);
                                       }),
                        insts.end());
        }

        changed = true;
    }

    return changed;
}

} // namespace sph
