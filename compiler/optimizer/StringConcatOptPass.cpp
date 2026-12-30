#include "StringConcatOptPass.hpp"
#include "Dominance.hpp"
#include "compiler/ir/IRBasicBlock.hpp"
#include "compiler/ir/IRFunction.hpp"
#include "compiler/ir/IRInstruction.hpp"
#include <algorithm>
#include <unordered_set>
#include <vector>

namespace sph {

namespace {

bool isSliceConcatCall(const IRInstruction* inst) noexcept {
    if (!inst || inst->getOpcode() != IROpcode::Call) return false;
    const auto& c = static_cast<const CallInst&>(*inst);
    return !c.isIndirect() && c.getCallee() == "sph_string_slice_concat" && c.getArgs().size() == 4;
}

std::shared_ptr<CallInst> traceConcatChainOperand(
    const IRValue* ptrVal,
    const std::vector<std::shared_ptr<IRInstruction>>& insts,
    const IRFunction& fn,
    size_t beforeIdx) {
    if (!ptrVal || !ptrVal->isInstruction()) return nullptr;
    const auto* inst = static_cast<const IRInstruction*>(ptrVal);
    if (isSliceConcatCall(inst) && fn.hasSingleUse(inst)) {
        for (size_t j = beforeIdx; j > 0; --j) {
            if (insts[j - 1].get() == inst) {
                return std::static_pointer_cast<CallInst>(insts[j - 1]);
            }
        }
    }
    // Trace through temporary string slice alloca: %load = load %gfp0(%alloca, 0) fed by store %concat, %gfp_s(%alloca, 0)
    if (inst->getOpcode() == IROpcode::Load) {
        const auto& ld = static_cast<const LoadInst&>(*inst);
        const IRValue* ldPtr = ld.getPointer().get();
        if (ldPtr && ldPtr->isInstruction() &&
            static_cast<const IRInstruction*>(ldPtr)->getOpcode() == IROpcode::GetFieldPtr) {
            const auto& gfp = static_cast<const GetFieldPtrInst&>(*ldPtr);
            if (gfp.getFieldIndex() == 0 && gfp.getByteOffset() == 0) {
                const IRValue* baseAlloca = gfp.getBasePtr().get();
                size_t loadPos = beforeIdx;
                for (size_t j = beforeIdx; j > 0; --j) {
                    if (insts[j - 1].get() == inst) {
                        loadPos = j - 1;
                        break;
                    }
                }
                for (size_t k = loadPos; k > 0; --k) {
                    const auto* sInst = insts[k - 1].get();
                    if (!sInst || sInst->getOpcode() != IROpcode::Store) continue;
                    const auto& st = static_cast<const StoreInst&>(*sInst);
                    const IRValue* stPtr = st.getPointer().get();
                    if (stPtr && stPtr->isInstruction() &&
                        static_cast<const IRInstruction*>(stPtr)->getOpcode() == IROpcode::GetFieldPtr) {
                        const auto& sgfp = static_cast<const GetFieldPtrInst&>(*stPtr);
                        if (sgfp.getBasePtr().get() == baseAlloca && sgfp.getFieldIndex() == 0) {
                            const IRValue* storedVal = st.getValue().get();
                            if (storedVal && storedVal->isInstruction() &&
                                isSliceConcatCall(static_cast<const IRInstruction*>(storedVal)) &&
                                fn.hasSingleUse(storedVal)) {
                                for (size_t m = k - 1; m > 0; --m) {
                                    if (insts[m - 1].get() == storedVal) {
                                        return std::static_pointer_cast<CallInst>(insts[m - 1]);
                                    }
                                }
                            }
                            return nullptr;
                        }
                    }
                }
            }
        }
    }
    return nullptr;
}

} // namespace

bool StringConcatOptPass::runOnFunction(IRFunction& fn) {
    if (fn.getBlocks().empty()) return false;
    bool changed = false;

    // 1. Optimize loop-carried `s = s . suffix` into MRU in-place `sph_string_append_len`
    DominatorTree dt(fn);
    auto loops = findNaturalLoops(fn, dt);
    for (const auto& loop : loops) {
        if (!loop.header) continue;
        for (const auto& bb : loop.blocks) {
            if (!bb) continue;
            for (const auto& inst : bb->getInstructions()) {
                if (!isSliceConcatCall(inst.get())) continue;
                auto* concatCall = static_cast<CallInst*>(inst.get());
                const IRValue* lhsPtr = concatCall->getArgs()[0].get();
                if (!lhsPtr || !lhsPtr->isInstruction() ||
                    static_cast<const IRInstruction*>(lhsPtr)->getOpcode() != IROpcode::Phi) {
                    continue;
                }
                const auto* phi = static_cast<const PhiInst*>(lhsPtr);
                if (phi->getParent() != loop.header) continue;

                // Reject self-append (`s = s . s`) where suffix pointer aliases phi
                const IRValue* rhsPtr = concatCall->getArgs()[2].get();
                if (rhsPtr == phi || rhsPtr == lhsPtr) continue;

                // Verify phi receives concatCall from inside the loop and pre-loop value is not aliased
                bool feedsBackFromThisConcat = false;
                bool unsafePreLoopAlias = false;
                for (const auto& [inBb, inVal] : phi->getIncoming()) {
                    if (!inBb) continue;
                    if (loop.blocks.count(inBb)) {
                        if (inVal.get() == concatCall) {
                            feedsBackFromThisConcat = true;
                        }
                    } else if (inVal && !inVal->isConstant()) {
                        // Ensure pre-loop incoming value has no other uses (except len extraction in preheader/header)
                        for (const IRInstruction* preUser : fn.getUsers(inVal.get())) {
                            if (!preUser || preUser == phi) continue;
                            if (preUser->getOpcode() == IROpcode::Call) {
                                const auto& pc = static_cast<const CallInst&>(*preUser);
                                if (pc.getCallee() == "sph_string_len") continue;
                            }
                            unsafePreLoopAlias = true;
                            break;
                        }
                    }
                }
                if (!feedsBackFromThisConcat || unsafePreLoopAlias) continue;

                // Ensure phi pointer has no users inside the loop other than concatCall itself
                // (users outside the loop run after loop exit, or phi's len/exit phi uses len separately)
                bool aliasedInLoop = false;
                for (const IRInstruction* user : fn.getUsers(phi)) {
                    if (!user || user == concatCall) continue;
                    if (user->getOpcode() == IROpcode::Phi) {
                        // Allow external exit-phi only
                        if (loop.blocks.count(user->getParent())) {
                            aliasedInLoop = true;
                            break;
                        }
                        continue;
                    }
                    if (loop.blocks.count(user->getParent())) {
                        aliasedInLoop = true;
                        break;
                    }
                }
                // Wait: after loop exits without taking the backedge, `phi` holds the latest buffer pointer.
                // Any read AFTER loop exit is safe; any read INSIDE the loop before concatCall (except self-concat) rejects.
                if (aliasedInLoop) continue;

                concatCall->setCallee("sph_string_append_len");
                changed = true;
            }
        }
    }

    // 2. Flatten multi-segment same-block concatenation chains (>= 3 segments, <= 16 segments)
    //    c1 = sph_string_slice_concat(p0, l0, p1, l1)   [single use in c2]
    //    c2 = sph_string_slice_concat(c1, len01, p2, l2)
    //    -> ptrs[i] = pi; lens[i] = li; sph_string_concat_n(N, ptrs, lens)
    for (auto& bb : fn.getBlocks()) {
        if (!bb) continue;
        auto& insts = bb->getInstructions();
        bool blockModified = true;
        while (blockModified) {
            blockModified = false;
            for (size_t i = 0; i < insts.size(); ++i) {
                if (!isSliceConcatCall(insts[i].get())) continue;
                auto tailCall = std::static_pointer_cast<CallInst>(insts[i]);

                // Collect left-associated segment chain within this basic block
                struct Seg {
                    std::shared_ptr<IRValue> ptr;
                    std::shared_ptr<IRValue> len;
                };
                std::vector<Seg> revSegs;
                std::vector<const IRInstruction*> deadIntermediate;
                std::shared_ptr<CallInst> cur = tailCall;

                while (cur && revSegs.size() < 15) {
                    revSegs.push_back({cur->getArgs()[2], cur->getArgs()[3]});
                    size_t curIdx = insts.size();
                    for (size_t j = i + 1; j > 0; --j) {
                        if (insts[j - 1].get() == cur.get()) {
                            curIdx = j - 1;
                            break;
                        }
                    }
                    if (auto leftCall = traceConcatChainOperand(cur->getArgs()[0].get(), insts, fn, curIdx)) {
                        deadIntermediate.push_back(leftCall.get());
                        cur = std::move(leftCall);
                        continue;
                    }
                    revSegs.push_back({cur->getArgs()[0], cur->getArgs()[1]});
                    break;
                }

                if (revSegs.size() < 3) continue;

                // Reverse into left-to-right order
                std::vector<Seg> segs(revSegs.rbegin(), revSegs.rend());
                size_t n = segs.size();
                auto ptrElemTy = PointerType::get(Type::getU8());
                auto ptrArrTy = ArrayType::get(ptrElemTy, n);
                auto lenArrTy = ArrayType::get(Type::getI64(), n);

                std::vector<std::shared_ptr<IRInstruction>> replacement;
                auto ptrsAlloca = std::make_shared<AllocaInst>(ptrArrTy, tailCall->getName() + ".parts");
                auto lensAlloca = std::make_shared<AllocaInst>(lenArrTy, tailCall->getName() + ".lens");

                IRBasicBlock* entryBb = fn.getEntryBlock();
                if (entryBb && entryBb != bb.get()) {
                    ptrsAlloca->setParent(entryBb);
                    lensAlloca->setParent(entryBb);
                    auto& entryInsts = entryBb->getInstructions();
                    size_t insPos = 0;
                    while (insPos < entryInsts.size() && entryInsts[insPos] &&
                           entryInsts[insPos]->getOpcode() == IROpcode::Alloca) {
                        ++insPos;
                    }
                    entryBb->insertInstruction(insPos, ptrsAlloca);
                    entryBb->insertInstruction(insPos + 1, lensAlloca);
                } else {
                    replacement.push_back(ptrsAlloca);
                    replacement.push_back(lensAlloca);
                }

                for (size_t k = 0; k < n; ++k) {
                    auto idxC = ConstantInt::get(static_cast<int64_t>(k), Type::getI64());
                    auto pSlot = std::make_shared<GetElementPtrInst>(
                        ptrsAlloca, idxC, ptrElemTy->getSize(), ptrElemTy, tailCall->getName() + ".ps." + std::to_string(k));
                    replacement.push_back(pSlot);
                    replacement.push_back(std::make_shared<StoreInst>(segs[k].ptr, pSlot));

                    auto lSlot = std::make_shared<GetElementPtrInst>(
                        lensAlloca, idxC, Type::getI64()->getSize(), Type::getI64(), tailCall->getName() + ".ls." + std::to_string(k));
                    replacement.push_back(lSlot);
                    replacement.push_back(std::make_shared<StoreInst>(segs[k].len, lSlot));
                }

                auto ptrsDecay = std::make_shared<CastInst>(ptrsAlloca, PointerType::get(ptrElemTy), tailCall->getName() + ".pdecay");
                auto lensDecay = std::make_shared<CastInst>(lensAlloca, PointerType::get(Type::getI64()), tailCall->getName() + ".ldecay");
                replacement.push_back(ptrsDecay);
                replacement.push_back(lensDecay);

                auto nCall = std::make_shared<CallInst>(
                    "sph_string_concat_n",
                    std::vector<std::shared_ptr<IRValue>>{
                        ConstantInt::get(static_cast<int64_t>(n), Type::getI32()),
                        ptrsDecay,
                        lensDecay
                    },
                    ptrElemTy,
                    tailCall->getName() + ".catn");
                replacement.push_back(nCall);

                for (auto& r : replacement) {
                    r->setParent(bb.get());
                }

                fn.replaceAllUsesWith(tailCall.get(), nCall);
                insts.insert(insts.begin() + static_cast<ptrdiff_t>(i), replacement.begin(), replacement.end());
                // Remove old tailCall which shifted to i + replacement.size()
                insts.erase(insts.begin() + static_cast<ptrdiff_t>(i + replacement.size()));
                if (!deadIntermediate.empty()) {
                    std::unordered_set<const IRInstruction*> deadSet(deadIntermediate.begin(), deadIntermediate.end());
                    insts.erase(std::remove_if(insts.begin(), insts.end(),
                        [&](const std::shared_ptr<IRInstruction>& candidate) {
                            return candidate && deadSet.count(candidate.get()) > 0;
                        }), insts.end());
                }
                fn.invalidateDefUse();
                changed = true;
                blockModified = true;
                break;
            }
        }
    }

    if (changed) fn.invalidateDefUse();
    return changed;
}

} // namespace sph
