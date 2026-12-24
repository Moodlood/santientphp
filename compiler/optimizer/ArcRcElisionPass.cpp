#include "ArcRcElisionPass.hpp"
#include "compiler/ir/IRBasicBlock.hpp"
#include "compiler/ir/IRFunction.hpp"
#include "compiler/ir/IRInstruction.hpp"
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace sph {

namespace {

bool isBarrierForRcElision(const IRInstruction& inst) noexcept {
    switch (inst.getOpcode()) {
        case IROpcode::Call:
        case IROpcode::Store:
        case IROpcode::Ret:
        case IROpcode::Br:
        case IROpcode::CondBr:
        case IROpcode::SetJmp:
            return true;
        default:
            return false;
    }
}

} // namespace

bool ArcRcElisionPass::runOnFunction(IRFunction& fn) {
    bool changed = false;

    for (auto& bb : fn.getBlocks()) {
        if (!bb) continue;
        auto& insts = bb->getInstructions();
        if (insts.empty()) continue;

        std::unordered_set<size_t> toErase;
        std::unordered_map<const IRValue*, std::vector<size_t>> activeRcRetains;
        std::unordered_map<const IRValue*, std::vector<size_t>> activeArcRetains;

        for (size_t i = 0; i < insts.size(); ++i) {
            const auto& inst = insts[i];
            if (!inst) continue;
            IROpcode op = inst->getOpcode();

            if (op == IROpcode::RcRetain) {
                const IRValue* p = static_cast<const RcRetainInst&>(*inst).getPtr().get();
                if (!p || (dynamic_cast<const ConstantInt*>(p) &&
                           static_cast<const ConstantInt*>(p)->getValue() == 0)) {
                    toErase.insert(i);
                    continue;
                }
                activeRcRetains[p].push_back(i);
                continue;
            }
            if (op == IROpcode::RcRelease) {
                const IRValue* p = static_cast<const RcReleaseInst&>(*inst).getPtr().get();
                if (!p || (dynamic_cast<const ConstantInt*>(p) &&
                           static_cast<const ConstantInt*>(p)->getValue() == 0)) {
                    toErase.insert(i);
                    continue;
                }
                auto it = activeRcRetains.find(p);
                if (it != activeRcRetains.end() && !it->second.empty()) {
                    size_t retainIdx = it->second.back();
                    it->second.pop_back();
                    toErase.insert(retainIdx);
                    toErase.insert(i);
                } else {
                    // Unmatched RcRelease may drop an aliased/parent reference holding p alive
                    activeRcRetains.clear();
                }
                continue;
            }
            if (op == IROpcode::ArcRetain) {
                const IRValue* p = static_cast<const ArcRetainInst&>(*inst).getPtr().get();
                if (!p || (dynamic_cast<const ConstantInt*>(p) &&
                           static_cast<const ConstantInt*>(p)->getValue() == 0)) {
                    toErase.insert(i);
                    continue;
                }
                activeArcRetains[p].push_back(i);
                continue;
            }
            if (op == IROpcode::ArcRelease) {
                const IRValue* p = static_cast<const ArcReleaseInst&>(*inst).getPtr().get();
                if (!p || (dynamic_cast<const ConstantInt*>(p) &&
                           static_cast<const ConstantInt*>(p)->getValue() == 0)) {
                    toErase.insert(i);
                    continue;
                }
                auto it = activeArcRetains.find(p);
                if (it != activeArcRetains.end() && !it->second.empty()) {
                    size_t retainIdx = it->second.back();
                    it->second.pop_back();
                    toErase.insert(retainIdx);
                    toErase.insert(i);
                } else {
                    // Unmatched ArcRelease may decrement an aliased strong reference
                    activeArcRetains.clear();
                }
                continue;
            }

            if (isBarrierForRcElision(*inst)) {
                // Calls/stores/terminators may observe or decrement refcounts
                activeRcRetains.clear();
                activeArcRetains.clear();
            }
        }

        if (!toErase.empty()) {
            std::vector<std::shared_ptr<IRInstruction>> kept;
            kept.reserve(insts.size() - toErase.size());
            for (size_t i = 0; i < insts.size(); ++i) {
                if (!toErase.count(i)) {
                    kept.push_back(std::move(insts[i]));
                }
            }
            insts = std::move(kept);
            changed = true;
        }
    }

    if (changed) fn.invalidateDefUse();
    return changed;
}

} // namespace sph

