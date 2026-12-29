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

const IRValue* unwrapWideningToI64(const IRValue* v) {
    if (!v) return nullptr;
    if (v->isInstruction()) {
        const auto* inst = static_cast<const IRInstruction*>(v);
        if (inst->getOpcode() == IROpcode::Cast) {
            const auto& op = static_cast<const CastInst*>(inst)->getOperand();
            const auto& dstTy = inst->getType();
            const auto& srcTy = op ? op->getType() : nullptr;
            if (op && dstTy && srcTy && dstTy->isInteger() && srcTy->isInteger()) {
                if (dstTy->getSize() > srcTy->getSize() ||
                    (dstTy->getSize() == srcTy->getSize() && dstTy->isEqual(*srcTy))) {
                    return op.get();
                }
            }
        }
    }
    return v;
}

IRBasicBlock* unwrapTrampoline(IRBasicBlock* bb) {
    std::unordered_set<const IRBasicBlock*> visited;
    for (int depth = 0; bb && depth < 8 && visited.insert(bb).second; ++depth) {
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

bool tryConstInt(const IRValue* v, int64_t& out);
bool isProvenNonNegative(const IRValue* v, const std::unordered_set<const IRValue*>& visited = {});

bool isBoundsCmp(const IRValue* condVal, const IRValue* idxVal, const IRValue* lenVal) {
    if (!condVal || !condVal->isInstruction()) return false;
    const auto* inst = static_cast<const IRInstruction*>(condVal);

    auto matchesVal = [](const IRValue* a, const IRValue* b) {
        return a == b || unwrapWideningToI64(a) == unwrapWideningToI64(b);
    };

    auto isLt0 = [&](const IRValue* v) -> bool {
        if (!v || !v->isInstruction()) return false;
        const auto* vi = static_cast<const IRInstruction*>(v);
        int64_t z = -1;
        if (vi->getOpcode() == IROpcode::Less) {
            const auto& cmp = static_cast<const BinaryInst&>(*vi);
            return matchesVal(cmp.getLhs().get(), idxVal) && tryConstInt(cmp.getRhs().get(), z) && z == 0;
        }
        if (vi->getOpcode() == IROpcode::Greater) {
            const auto& cmp = static_cast<const BinaryInst&>(*vi);
            return matchesVal(cmp.getRhs().get(), idxVal) && tryConstInt(cmp.getLhs().get(), z) && z == 0;
        }
        return false;
    };

    auto isGeLen = [&](const IRValue* v) -> bool {
        if (!v || !v->isInstruction()) return false;
        const auto* vi = static_cast<const IRInstruction*>(v);
        if (vi->getOpcode() == IROpcode::GreaterEqual) {
            const auto& cmp = static_cast<const BinaryInst&>(*vi);
            return matchesVal(cmp.getLhs().get(), idxVal) && matchesVal(cmp.getRhs().get(), lenVal);
        }
        if (vi->getOpcode() == IROpcode::LessEqual) {
            const auto& cmp = static_cast<const BinaryInst&>(*vi);
            return matchesVal(cmp.getRhs().get(), idxVal) && matchesVal(cmp.getLhs().get(), lenVal);
        }
        return false;
    };

    if (inst->getOpcode() == IROpcode::LogicalOr) {
        const auto& orInst = static_cast<const BinaryInst&>(*inst);
        return (isLt0(orInst.getLhs().get()) && isGeLen(orInst.getRhs().get())) ||
               (isLt0(orInst.getRhs().get()) && isGeLen(orInst.getLhs().get()));
    }
    if (isGeLen(condVal) && isProvenNonNegative(idxVal)) {
        return true;
    }
    return false;
}

bool matchTrapBlock(const CondBranchInst& condBr,
                    IRBasicBlock* bb,
                    IRBasicBlock* okBb,
                    const IRValue*& outIdx,
                    const IRValue*& outLen) {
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
    if (!outIdx || !outLen) return false;
    return isBoundsCmp(condBr.getCondition().get(), outIdx, outLen);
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
            const auto& op = static_cast<const CastInst*>(inst)->getOperand();
            const auto& dstTy = inst->getType();
            const auto& srcTy = op ? op->getType() : nullptr;
            if (op && dstTy && srcTy && dstTy->isInteger() && srcTy->isInteger() &&
                dstTy->getSize() >= srcTy->getSize()) {
                int64_t c = 0;
                if (tryConstInt(op.get(), c)) {
                    bool isSignedSrc = srcTy->isI32() || srcTy->isI64();
                    if (isSignedSrc || c >= 0) {
                        out = c;
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

bool isProvenNonNegative(const IRValue* v, const std::unordered_set<const IRValue*>& visited) {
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
    const IRValue* rawIdx = unwrapWideningToI64(idxVal);
    const IRValue* rawLen = unwrapWideningToI64(lenVal);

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
        if (!iv || !iv->getType() || !iv->getType()->isInteger()) continue;

        // Verify ALL outside incoming edges start >= 0 and ALL in-loop edges step strictly by +1
        bool hasOutside = false;
        bool allOutsideNonNeg = true;
        bool hasInLoop = false;
        bool allInLoopStepOne = true;
        for (const auto& [inBb, inVal] : iv->getIncoming()) {
            if (!inBb || !inVal) {
                allOutsideNonNeg = false;
                allInLoopStepOne = false;
                continue;
            }
            if (!loop.blocks.count(inBb)) {
                hasOutside = true;
                int64_t initC = 0;
                if (!(tryConstInt(inVal.get(), initC) && initC >= 0)) {
                    allOutsideNonNeg = false;
                }
            } else {
                hasInLoop = true;
                bool edgeStepOne = false;
                if (inVal->isInstruction() && static_cast<const IRInstruction*>(inVal.get())->getOpcode() == IROpcode::Add) {
                    const auto& add = static_cast<const BinaryInst&>(*inVal);
                    int64_t stepC = 0;
                    if (add.getLhs().get() == iv && tryConstInt(add.getRhs().get(), stepC) && stepC == 1) {
                        edgeStepOne = true;
                    } else if (add.getRhs().get() == iv && tryConstInt(add.getLhs().get(), stepC) && stepC == 1) {
                        edgeStepOne = true;
                    }
                }
                if (!edgeStepOne) allInLoopStepOne = false;
            }
        }
        if (!hasOutside || !allOutsideNonNeg || !hasInLoop || !allInLoopStepOne) continue;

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
            if (!upper || !upper->getType() || !upper->getType()->isEqual(*iv->getType())) {
                // Allow matching widened upper if widening preserved signedness/value
                if (unwrapWideningToI64(upper) == rawLen && rawLen && rawLen->getType() &&
                    rawLen->getType()->isEqual(*iv->getType())) {
                    return true;
                }
                int64_t uC = 0, lC = 0;
                if (tryConstInt(upper, uC) && tryConstInt(lenVal, lC) && uC >= 0 && uC <= lC) return true;
                return false;
            }
            if (upper == lenVal || unwrapWideningToI64(upper) == rawLen) return true;
            int64_t uC = 0, lC = 0;
            if (tryConstInt(upper, uC) && tryConstInt(lenVal, lC) && uC >= 0 && uC <= lC) return true;
            return false;
        };

        if (condInst->getOpcode() == IROpcode::Less) {
            const auto& cmp = static_cast<const BinaryInst&>(*condInst);
            if ((cmp.getLhs().get() == iv || unwrapWideningToI64(cmp.getLhs().get()) == iv) &&
                matchesBound(cmp.getRhs().get())) {
                return true;
            }
        } else if (condInst->getOpcode() == IROpcode::Greater) {
            const auto& cmp = static_cast<const BinaryInst&>(*condInst);
            if ((cmp.getRhs().get() == iv || unwrapWideningToI64(cmp.getRhs().get()) == iv) &&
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

    const DominatorTree& dt = getCachedDominatorTree(fn);
    const auto& loops = getCachedNaturalLoops(fn);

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
        if (matchTrapBlock(condBr, trapBb, okBb, idxVal, lenVal)) {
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
            CheckKey rawK{unwrapWideningToI64(c.idxVal), unwrapWideningToI64(c.lenVal)};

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
        const auto& insts = c.checkBb->getInstructions();
        if (!insts.empty() && insts.back()->getOpcode() == IROpcode::CondBr) {
            c.checkBb->replaceInstruction(insts.size() - 1, std::make_shared<BranchInst>(c.okBb));
        }
    }
    fn.invalidateDefUse();
    return true;
}

} // namespace sph

