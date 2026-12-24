#include "BoundsCheckEliminationPass.hpp"
#include "Dominance.hpp"
#include "compiler/ir/IRBasicBlock.hpp"
#include "compiler/ir/IRFunction.hpp"
#include "compiler/ir/IRInstruction.hpp"
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace sph {

namespace {

struct BoundsCheckInfo {
    IRBasicBlock* checkBb = nullptr;
    IRBasicBlock* trapBb = nullptr;
    IRBasicBlock* okBb = nullptr;
    const IRValue* idxVal = nullptr;
    const IRValue* lenVal = nullptr;
};

const IRValue* unwrapCastToI64(const IRValue* v) {
    if (!v) return nullptr;
    if (v->isInstruction()) {
        const auto* inst = static_cast<const IRInstruction*>(v);
        if (inst->getOpcode() == IROpcode::Cast) {
            return static_cast<const CastInst*>(inst)->getOperand().get();
        }
    }
    return v;
}

IRBasicBlock* unwrapTrampoline(IRBasicBlock* bb) {
    for (int depth = 0; bb && depth < 8; ++depth) {
        const auto& insts = bb->getInstructions();
        if (insts.size() == 1 && insts[0] && insts[0]->getOpcode() == IROpcode::Br) {
            IRBasicBlock* next = static_cast<const BranchInst&>(*insts[0]).getTarget();
            if (next && next != bb) {
                bb = next;
                continue;
            }
        }
        break;
    }
    return bb;
}

bool matchTrapBlock(IRBasicBlock* bb, IRBasicBlock* okBb, const IRValue*& outIdx, const IRValue*& outLen) {
    if (!bb) return false;
    const auto& insts = bb->getInstructions();
    if (insts.size() != 2) return false;
    if (insts[0]->getOpcode() != IROpcode::Call || insts[1]->getOpcode() != IROpcode::Br) return false;
    const auto& call = static_cast<const CallInst&>(*insts[0]);
    const auto& br = static_cast<const BranchInst&>(*insts[1]);
    if (call.isIndirect() || call.getCallee() != "sph_trap_bounds") return false;
    if (unwrapTrampoline(br.getTarget()) != unwrapTrampoline(okBb)) return false;
    if (call.getArgs().size() < 4) return false;
    outIdx = call.getArgs()[2].get();
    outLen = call.getArgs()[3].get();
    return outIdx != nullptr && outLen != nullptr;
}

bool tryConstInt(const IRValue* v, int64_t& out) {
    if (!v) return false;
    if (v->isConstant()) {
        if (const auto* ci = dynamic_cast<const ConstantInt*>(v)) {
            out = ci->getValue();
            return true;
        }
    }
    if (v->isInstruction()) {
        const auto* inst = static_cast<const IRInstruction*>(v);
        if (inst->getOpcode() == IROpcode::Cast) {
            return tryConstInt(static_cast<const CastInst*>(inst)->getOperand().get(), out);
        }
    }
    return false;
}

bool isProvenNonNegative(const IRValue* v, const std::unordered_set<const IRValue*>& visited = {}) {
    int64_t c = 0;
    if (tryConstInt(v, c)) return c >= 0;
    if (!v || !v->isInstruction() || visited.count(v)) return false;
    const auto* inst = static_cast<const IRInstruction*>(v);
    if (inst->getOpcode() == IROpcode::Cast) {
        const auto* cast = static_cast<const CastInst*>(inst);
        const auto& srcTy = cast->getOperand()->getType();
        if (srcTy && (srcTy->isU8() || srcTy->isU16() || srcTy->isU32() || srcTy->isU64() || srcTy->isUsize())) {
            return true;
        }
        auto nextVis = visited;
        nextVis.insert(v);
        return isProvenNonNegative(cast->getOperand().get(), nextVis);
    }
    return false;
}

bool checkLoopGuardedIndex(const IRValue* idxVal,
                           const IRValue* lenVal,
                           const IRBasicBlock* checkBb,
                           const std::vector<NaturalLoop>& loops,
                           const DominatorTree& dt) {
    const IRValue* rawIdx = unwrapCastToI64(idxVal);
    const IRValue* rawLen = unwrapCastToI64(lenVal);

    auto matchIndVarInLoop = [&](const NaturalLoop& loop, const IRValue* cand) -> const PhiInst* {
        if (!cand || !cand->isInstruction()) return nullptr;
        if (static_cast<const IRInstruction*>(cand)->getOpcode() == IROpcode::Phi) {
            const auto* phi = static_cast<const PhiInst*>(cand);
            return (phi->getParent() == loop.header) ? phi : nullptr;
        }
        return nullptr;
    };

    for (const auto& loop : loops) {
        if (!loop.blocks.count(const_cast<IRBasicBlock*>(checkBb))) continue;

        const PhiInst* iv = matchIndVarInLoop(loop, idxVal);
        if (!iv) iv = matchIndVarInLoop(loop, rawIdx);
        if (!iv) continue;

        // Verify IV starts >= 0 in preheader and advances monotonically by +1 in latch
        bool initNonNeg = false;
        bool stepOne = false;
        for (const auto& [inBb, inVal] : iv->getIncoming()) {
            if (!inBb || !inVal) continue;
            if (!loop.blocks.count(inBb)) {
                int64_t initC = 0;
                if (tryConstInt(inVal.get(), initC) && initC >= 0) {
                    initNonNeg = true;
                }
            } else if (inVal->isInstruction() && static_cast<const IRInstruction*>(inVal.get())->getOpcode() == IROpcode::Add) {
                const auto& add = static_cast<const BinaryInst&>(*inVal);
                int64_t stepC = 0;
                if (add.getLhs().get() == iv && tryConstInt(add.getRhs().get(), stepC) && stepC == 1) {
                    stepOne = true;
                } else if (add.getRhs().get() == iv && tryConstInt(add.getLhs().get(), stepC) && stepC == 1) {
                    stepOne = true;
                }
            }
        }
        if (!initNonNeg || !stepOne) continue;

        // Check header (or dominating block inside loop) compares iv < lenVal
        const auto* hdrTerm = loop.header ? loop.header->getTerminator() : nullptr;
        if (!hdrTerm || hdrTerm->getOpcode() != IROpcode::CondBr) continue;
        const auto& condBr = static_cast<const CondBranchInst&>(*hdrTerm);
        if (!condBr.getTrueTarget() || !loop.blocks.count(condBr.getTrueTarget())) continue;
        if (!dt.dominates(condBr.getTrueTarget(), checkBb) && condBr.getTrueTarget() != checkBb) continue;

        const auto* condVal = condBr.getCondition().get();
        if (!condVal || !condVal->isInstruction()) continue;
        const auto* condInst = static_cast<const IRInstruction*>(condVal);

        auto matchesBound = [&](const IRValue* upper) -> bool {
            if (upper == lenVal || unwrapCastToI64(upper) == rawLen) return true;
            int64_t uC = 0, lC = 0;
            if (tryConstInt(upper, uC) && tryConstInt(lenVal, lC) && uC <= lC) return true;
            return false;
        };

        if (condInst->getOpcode() == IROpcode::Less) {
            const auto& cmp = static_cast<const BinaryInst&>(*condInst);
            if ((cmp.getLhs().get() == iv || unwrapCastToI64(cmp.getLhs().get()) == iv) &&
                matchesBound(cmp.getRhs().get())) {
                return true;
            }
        } else if (condInst->getOpcode() == IROpcode::Greater) {
            const auto& cmp = static_cast<const BinaryInst&>(*condInst);
            if ((cmp.getRhs().get() == iv || unwrapCastToI64(cmp.getRhs().get()) == iv) &&
                matchesBound(cmp.getLhs().get())) {
                return true;
            }
        }
    }
    return false;
}

struct CheckKey {
    const IRValue* idx;
    const IRValue* len;
    bool operator==(const CheckKey& o) const noexcept { return idx == o.idx && len == o.len; }
};

struct CheckKeyHash {
    size_t operator()(const CheckKey& k) const noexcept {
        return std::hash<const IRValue*>{}(k.idx) ^ (std::hash<const IRValue*>{}(k.len) * 0x9e3779b97f4a7c15ULL);
    }
};

} // namespace

bool BoundsCheckEliminationPass::runOnFunction(IRFunction& fn) {
    if (fn.getBlocks().size() < 2) return false;

    DominatorTree dt(fn);
    auto loops = findNaturalLoops(fn, dt);

    std::vector<BoundsCheckInfo> checks;
    for (const auto& bb : fn.getBlocks()) {
        if (!bb || !dt.isReachable(bb.get())) continue;
        const auto* term = bb->getTerminator();
        if (!term || term->getOpcode() != IROpcode::CondBr) continue;
        const auto& condBr = static_cast<const CondBranchInst&>(*term);
        IRBasicBlock* trapBb = condBr.getTrueTarget();
        IRBasicBlock* okBb = condBr.getFalseTarget();
        const IRValue* idxVal = nullptr;
        const IRValue* lenVal = nullptr;
        if (matchTrapBlock(trapBb, okBb, idxVal, lenVal)) {
            checks.push_back(BoundsCheckInfo{bb.get(), trapBb, okBb, idxVal, lenVal});
        }
    }

    if (checks.empty()) return false;

    std::unordered_map<const IRBasicBlock*, BoundsCheckInfo> blockToCheck;
    for (const auto& c : checks) {
        blockToCheck[c.checkBb] = c;
    }

    std::vector<BoundsCheckInfo> toEliminate;
    std::unordered_set<CheckKey, CheckKeyHash> activeProven;

    auto walkDom = [&](auto& self, const IRBasicBlock* bb) -> void {
        if (!bb) return;
        std::vector<CheckKey> addedHere;

        auto it = blockToCheck.find(bb);
        if (it != blockToCheck.end()) {
            const BoundsCheckInfo& c = it->second;
            CheckKey k{c.idxVal, c.lenVal};
            CheckKey rawK{unwrapCastToI64(c.idxVal), unwrapCastToI64(c.lenVal)};

            bool proven = false;
            int64_t idxC = 0, lenC = 0;
            if (tryConstInt(c.idxVal, idxC) && tryConstInt(c.lenVal, lenC) && idxC >= 0 && idxC < lenC) {
                proven = true;
            } else if (activeProven.count(k) || activeProven.count(rawK)) {
                proven = true;
            } else if (checkLoopGuardedIndex(c.idxVal, c.lenVal, c.checkBb, loops, dt)) {
                proven = true;
            }

            if (proven) {
                toEliminate.push_back(c);
            } else {
                // On the okBb path (where this check succeeded without trapping), this check is now proven
                if (activeProven.insert(k).second) addedHere.push_back(k);
                if (activeProven.insert(rawK).second) addedHere.push_back(rawK);
            }
        }

        for (IRBasicBlock* child : dt.getChildren(bb)) {
            if (it != blockToCheck.end() && child == it->second.trapBb) {
                continue;
            }
            self(self, child);
        }

        for (const auto& ak : addedHere) {
            activeProven.erase(ak);
        }
    };

    if (auto* entry = fn.getEntryBlock()) {
        walkDom(walkDom, entry);
    }

    if (toEliminate.empty()) return false;

    for (const auto& c : toEliminate) {
        auto& insts = c.checkBb->getInstructions();
        if (!insts.empty() && insts.back()->getOpcode() == IROpcode::CondBr) {
            insts.back() = std::make_shared<BranchInst>(c.okBb);
        }
    }
    fn.invalidateDefUse();
    return true;
}

} // namespace sph

