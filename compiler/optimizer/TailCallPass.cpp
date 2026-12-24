#include "TailCallPass.hpp"
#include "Dominance.hpp"
#include "compiler/ir/IRBasicBlock.hpp"
#include "compiler/ir/IRInstruction.hpp"
#include <algorithm>
#include <vector>

namespace sph {

namespace {

bool tryRewriteAdditiveRecursion(IRFunction& fn) {
    const auto& retTy = fn.getReturnType();
    if (!retTy || (!retTy->isI32() && !retTy->isI64())) return false;
    if (fn.getBlocks().empty()) return false;

    const auto& params = fn.getParameters();
    size_t selfCalls = 0;
    IRBasicBlock* recBb = nullptr;
    std::shared_ptr<CallInst> recCall = nullptr;
    std::shared_ptr<BinaryInst> recAdd = nullptr;
    std::shared_ptr<IRValue> addTerm = nullptr;

    for (const auto& bb : fn.getBlocks()) {
        if (!bb) continue;
        const auto& insts = bb->getInstructions();
        for (size_t i = 0; i < insts.size(); ++i) {
            const auto& inst = insts[i];
            if (!inst) continue;
            IROpcode op = inst->getOpcode();
            if (op == IROpcode::Alloca || op == IROpcode::SetJmp || op == IROpcode::Store ||
                op == IROpcode::RcAlloc || op == IROpcode::RcRetain || op == IROpcode::RcRelease ||
                op == IROpcode::ArcAlloc || op == IROpcode::ArcRetain || op == IROpcode::ArcRelease) {
                return false;
            }
            if (op == IROpcode::Call) {
                const auto& c = static_cast<const CallInst&>(*inst);
                if (c.isIndirect() || c.getCallee() != fn.getName()) {
                    return false;
                }
                ++selfCalls;
                if (selfCalls > 1) return false;
                if (i + 2 < insts.size() &&
                    insts[i + 1]->getOpcode() == IROpcode::Add &&
                    insts[i + 2]->getOpcode() == IROpcode::Ret) {
                    auto addInst = std::static_pointer_cast<BinaryInst>(insts[i + 1]);
                    const auto& ret = static_cast<const RetInst&>(*insts[i + 2]);
                    if (ret.hasValue() && ret.getValue().get() == addInst.get() && fn.hasSingleUse(inst.get())) {
                        if (addInst->getLhs().get() == inst.get()) {
                            addTerm = addInst->getRhs();
                        } else if (addInst->getRhs().get() == inst.get()) {
                            addTerm = addInst->getLhs();
                        }
                        if (addTerm && recCall == nullptr) {
                            recBb = bb.get();
                            recCall = std::static_pointer_cast<CallInst>(inst);
                            recAdd = std::move(addInst);
                        }
                    }
                }
            }
        }
    }

    if (selfCalls != 1 || !recBb || !recCall || !recAdd || !addTerm) return false;
    if (recCall->getArgs().size() != params.size()) return false;
    DominatorTree dt(fn);
    if (!dt.isReachable(recBb)) return false;
    // Reject if entry block itself is the recursive return block (would need preheader split; ensure safe CFG)
    IRBasicBlock* oldEntry = fn.getEntryBlock();
    if (!oldEntry || oldEntry == recBb) return false;

    // Create a clean preheader entry -> loop header so Phis sit at loopHdr with incoming [oldPreheader, recBb]
    IRBasicBlock* loopHdr = fn.createBlock("tailrec.hdr");
    // Move oldEntry's instructions into loopHdr EXCEPT create a fresh entry trampoline
    // Wait: moving oldEntry instructions cleanly shifts entry into loopHdr while keeping oldEntry's predecessors empty!
    auto& newEntryInsts = oldEntry->getInstructions();
    auto& hdrInsts = loopHdr->getInstructions();
    hdrInsts = std::move(newEntryInsts);
    for (auto& hi : hdrInsts) {
        if (hi) hi->setParent(loopHdr);
    }
    newEntryInsts.clear();
    auto jumpToHdr = std::make_shared<BranchInst>(loopHdr);
    jumpToHdr->setParent(oldEntry);
    newEntryInsts.push_back(jumpToHdr);

    // Build accumulator Phi & parameter Phis in loopHdr
    auto zeroAcc = ConstantInt::get(0, retTy);
    auto accPhi = std::make_shared<PhiInst>(retTy, ".tail.acc");
    accPhi->setParent(loopHdr);
    accPhi->addIncoming(oldEntry, zeroAcc);

    std::vector<std::shared_ptr<PhiInst>> paramPhis;
    paramPhis.reserve(params.size());
    for (size_t i = 0; i < params.size(); ++i) {
        auto pPhi = std::make_shared<PhiInst>(params[i]->getType(), params[i]->getName() + ".loop");
        pPhi->setParent(loopHdr);
        pPhi->addIncoming(oldEntry, params[i]);
        pPhi->addIncoming(recBb, recCall->getArgs()[i]);
        paramPhis.push_back(pPhi);
    }

    // Replace uses of original parameters across loop blocks (skipping newly built Phi incoming entries!)
    for (size_t i = 0; i < params.size(); ++i) {
        const IRValue* oldP = params[i].get();
        for (const auto& bb : fn.getBlocks()) {
            if (!bb || bb.get() == oldEntry) continue;
            for (const auto& inst : bb->getInstructions()) {
                if (inst.get() == paramPhis[i].get()) continue;
                replaceOperandInInstruction(*inst, oldP, paramPhis[i]);
            }
        }
    }

    // Note: recCall->getArgs() AND addTerm were already updated by parameter replacement if they referenced params!
    // Re-update accPhi incoming with updated addTerm:
    auto nextAcc = std::make_shared<BinaryInst>(IROpcode::Add, accPhi, addTerm, retTy, ".tail.acc.next");
    nextAcc->setParent(recBb);
    accPhi->addIncoming(recBb, nextAcc);

    // Also update any Phi in targets of oldEntry? oldEntry only jumped; if any Phi in blocks referenced oldEntry as incoming, point to loopHdr!
    for (const auto& bb : fn.getBlocks()) {
        if (!bb || bb.get() == loopHdr) continue;
        for (const auto& inst : bb->getInstructions()) {
            if (inst->getOpcode() != IROpcode::Phi) break;
            auto phi = std::static_pointer_cast<PhiInst>(inst);
            for (auto& [inBb, inVal] : phi->getIncomingMutable()) {
                if (inBb == oldEntry) inBb = loopHdr;
            }
        }
    }

    // Prepend Phis to loopHdr (keep existing Phis after new Phis or together at top of loopHdr)
    std::vector<std::shared_ptr<IRInstruction>> combinedHdr;
    combinedHdr.push_back(accPhi);
    for (auto& pp : paramPhis) combinedHdr.push_back(pp);
    for (auto& hi : hdrInsts) combinedHdr.push_back(std::move(hi));
    hdrInsts = std::move(combinedHdr);

    // Update all base-case RetInsts (other than recBb) to return accPhi + baseVal
    for (const auto& bb : fn.getBlocks()) {
        if (!bb || bb.get() == recBb) continue;
        auto& insts = bb->getInstructions();
        if (!insts.empty() && insts.back()->getOpcode() == IROpcode::Ret) {
            auto ret = std::static_pointer_cast<RetInst>(insts.back());
            if (ret->hasValue() && ret->getValue()) {
                auto finalSum = std::make_shared<BinaryInst>(IROpcode::Add, accPhi, ret->getValue(), retTy, ".tail.ret");
                finalSum->setParent(bb.get());
                insts.insert(insts.end() - 1, finalSum);
                ret->setValue(finalSum);
            }
        }
    }

    // Replace [recCall, recAdd, Ret] in recBb with [nextAcc, Br(loopHdr)]
    auto& recInsts = recBb->getInstructions();
    recInsts.pop_back(); // Ret
    recInsts.pop_back(); // recAdd
    recInsts.pop_back(); // recCall
    recInsts.push_back(nextAcc);
    auto backBr = std::make_shared<BranchInst>(loopHdr);
    backBr->setParent(recBb);
    recInsts.push_back(backBr);

    fn.invalidateDefUse();
    return true;
}

} // namespace

bool TailCallPass::runOnFunction(IRFunction& function) {
    bool changed = false;

    if (tryRewriteAdditiveRecursion(function)) {
        changed = true;
    }

    bool hasSetJmp = false;
    for (const auto& bb : function.getBlocks()) {
        for (const auto& inst : bb->getInstructions()) {
            if (inst && inst->getOpcode() == IROpcode::SetJmp) {
                hasSetJmp = true;
                break;
            }
        }
        if (hasSetJmp) break;
    }
    if (hasSetJmp) return changed;

    for (const auto& bb : function.getBlocks()) {
        const auto& insts = bb->getInstructions();
        if (insts.size() < 2) continue;

        // Check if last instruction is RetInst
        const auto& lastInst = insts.back();
        if (lastInst->getOpcode() != IROpcode::Ret) continue;

        const auto& prevInst = insts[insts.size() - 2];
        if (prevInst->getOpcode() != IROpcode::Call) continue;

        const auto& ret = static_cast<const RetInst&>(*lastInst);
        auto call = std::static_pointer_cast<CallInst>(prevInst);

        if (call->isTailCall() || call->isIndirect()) continue;

        // Do not mark self-tail-call if a stack alloca pointer flows into arguments (unsafe frame reuse)
        bool unsafeAllocaArg = false;
        if (call->getCallee() == function.getName()) {
            for (const auto& arg : call->getArgs()) {
                if (arg && arg->isInstruction()) {
                    IROpcode aop = static_cast<const IRInstruction*>(arg.get())->getOpcode();
                    if (aop == IROpcode::Alloca || aop == IROpcode::AddressOf ||
                        aop == IROpcode::GetFieldPtr || aop == IROpcode::GetElementPtr) {
                        unsafeAllocaArg = true;
                        break;
                    }
                }
            }
        }
        if (unsafeAllocaArg) continue;

        // If function returns void, call must be void
        if (function.getReturnType()->isVoid()) {
            call->setTailCall(true);
            changed = true;
        } else if (ret.hasValue() && ret.getValue().get() == call.get()) {
            // Returned value is exactly the call instruction's result
            call->setTailCall(true);
            changed = true;
        }
    }

    return changed;
}

} // namespace sph
