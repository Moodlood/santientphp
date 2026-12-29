#include "LoopVectorizePass.hpp"
#include "Dominance.hpp"
#include "compiler/ir/IRBasicBlock.hpp"
#include "compiler/ir/IRFunction.hpp"
#include "compiler/ir/IRInstruction.hpp"
#include <cstdint>
#include <vector>

namespace sph {

namespace {

bool matchConstZeroOrInt(const IRValue* v, int64_t& out) {
    if (const auto* ci = dynamic_cast<const ConstantInt*>(v)) {
        out = ci->getValue();
        return true;
    }
    return false;
}

bool isLoopInvariantOperand(const IRValue* v, const NaturalLoop& loop, const DominatorTree& dt) {
    if (!v) return false;
    if (v->isConstant() || v->isParameter()) return true;
    if (v->isInstruction()) {
        const auto* inst = static_cast<const IRInstruction*>(v);
        if (!inst->getParent() || loop.blocks.count(inst->getParent()) > 0) return false;
        return dt.dominates(inst->getParent(), loop.preheader);
    }
    return false;
}

bool hasUsesOutsideLoop(const IRValue* v, const IRFunction& fn, const NaturalLoop& loop) {
    if (!v) return false;
    for (const auto& bb : fn.getBlocks()) {
        if (!bb || loop.blocks.count(bb.get()) > 0) continue;
        for (const auto& inst : bb->getInstructions()) {
            if (!inst) continue;
            for (const IRValue* op : getInstructionOperands(*inst)) {
                if (op == v) return true;
            }
        }
    }
    return false;
}

} // namespace

bool LoopVectorizePass::runOnFunction(IRFunction& fn) {
    if (fn.getBlocks().size() < 3) return false;

    const DominatorTree& dt = getCachedDominatorTree(fn);
    const auto& loops = getCachedNaturalLoops(fn);
    if (loops.empty()) return false;

    bool changed = false;

    for (const auto& loop : loops) {
        if (loop.blocks.size() != 2 || !loop.header || !loop.preheader) continue;
        if (loop.latches.size() != 1) continue;

        IRBasicBlock* body = loop.latches[0];
        if (!body || body == loop.header) continue;

        // Check header: 2 Phis (iv, acc), 1 Less cmp, CondBr(cmp, body, exit)
        const auto& hdrInsts = loop.header->getInstructions();
        if (hdrInsts.size() != 4) continue;
        if (hdrInsts[0]->getOpcode() != IROpcode::Phi ||
            hdrInsts[1]->getOpcode() != IROpcode::Phi ||
            hdrInsts[2]->getOpcode() != IROpcode::Less ||
            hdrInsts[3]->getOpcode() != IROpcode::CondBr) {
            continue;
        }

        auto ivPhi = std::static_pointer_cast<PhiInst>(hdrInsts[0]);
        auto accPhi = std::static_pointer_cast<PhiInst>(hdrInsts[1]);
        const auto& cmp = static_cast<const BinaryInst&>(*hdrInsts[2]);
        const auto& condBr = static_cast<const CondBranchInst&>(*hdrInsts[3]);
        if (condBr.getTrueTarget() != body) continue;
        IRBasicBlock* exitBb = condBr.getFalseTarget();
        if (!exitBb) continue;

        // Canonicalize: if hdrInsts[0] is not cmp.lhs, swap
        if (cmp.getLhs().get() != ivPhi.get()) {
            if (cmp.getLhs().get() == accPhi.get()) {
                std::swap(ivPhi, accPhi);
            } else {
                continue;
            }
        }
        std::shared_ptr<IRValue> limitVal = cmp.getRhs();
        if (!ivPhi->getType()->isI64() && !ivPhi->getType()->isI32()) continue;
        if (!limitVal || !limitVal->getType() || !limitVal->getType()->isEqual(*ivPhi->getType())) continue;
        if (limitVal->isInstruction()) {
            const auto* limInst = static_cast<const IRInstruction*>(limitVal.get());
            if (!limInst->getParent() || loop.blocks.count(limInst->getParent()) ||
                !dt.dominates(limInst->getParent(), loop.preheader)) {
                continue;
            }
        }

        const auto& accTy = accPhi->getType();
        if (!accTy) continue;

        // Validate IV init == 0 and acc init
        auto ivInit = ivPhi->getIncomingValue(loop.preheader);
        auto ivNext = ivPhi->getIncomingValue(body);
        auto accInit = accPhi->getIncomingValue(loop.preheader);
        auto accNext = accPhi->getIncomingValue(body);
        if (!ivInit || !ivNext || !accInit || !accNext) continue;

        int64_t startIdx = -1;
        if (!matchConstZeroOrInt(ivInit.get(), startIdx) || startIdx != 0) continue;

        // Verify preheader ends with unconditional jump to loop.header and header has only 2 predecessors
        auto hdrPreds = getPredecessors(*loop.header, fn);
        if (hdrPreds.size() != 2) continue;
        auto bodyPreds = getPredecessors(*body, fn);
        if (bodyPreds.size() != 1 || bodyPreds[0] != loop.header) continue;
        auto& preInsts = loop.preheader->getInstructions();
        if (preInsts.empty() || preInsts.back()->getOpcode() != IROpcode::Br) continue;
        if (static_cast<const BranchInst&>(*preInsts.back()).getTarget() != loop.header) continue;

        const auto& bodyInsts = body->getInstructions();

        // Fast-path A: Pure arithmetic affine induction accumulation
        //   while (iv < limit) { acc = acc + coeff * iv; iv = iv + 1; }
        // Exact wrap-safe two's-complement closed form in Z / 2^w Z for all 0 < limit <= INT_MAX:
        //   tri = ((limit & 1) == 0) ? ((limit >> 1) * (limit - 1)) : (limit * ((limit - 1) >> 1))
        //   res = accInit + coeff * tri
        if ((ivPhi->getType()->isI64() || ivPhi->getType()->isI32()) &&
            accTy->isEqual(*ivPhi->getType()) &&
            (bodyInsts.size() == 3 || bodyInsts.size() == 4) &&
            bodyInsts.back()->getOpcode() == IROpcode::Br &&
            static_cast<const BranchInst&>(*bodyInsts.back()).getTarget() == loop.header &&
            !hasUsesOutsideLoop(ivPhi.get(), fn, loop)) {
            std::shared_ptr<IRValue> coeffVal;
            const BinaryInst* addAccPtr = nullptr;
            const BinaryInst* addIvPtr = nullptr;
            const IRInstruction* mulInstPtr = nullptr;

            if (bodyInsts.size() == 3 &&
                bodyInsts[0]->getOpcode() == IROpcode::Add &&
                bodyInsts[1]->getOpcode() == IROpcode::Add) {
                const auto& b0 = static_cast<const BinaryInst&>(*bodyInsts[0]);
                const auto& b1 = static_cast<const BinaryInst&>(*bodyInsts[1]);
                if (accNext.get() == &b0 && ivNext.get() == &b1) {
                    addAccPtr = &b0;
                    addIvPtr = &b1;
                } else if (accNext.get() == &b1 && ivNext.get() == &b0) {
                    addAccPtr = &b1;
                    addIvPtr = &b0;
                }
                if (addAccPtr &&
                    ((addAccPtr->getLhs().get() == accPhi.get() && addAccPtr->getRhs().get() == ivPhi.get()) ||
                     (addAccPtr->getRhs().get() == accPhi.get() && addAccPtr->getLhs().get() == ivPhi.get()))) {
                    coeffVal = ConstantInt::get(1, accTy);
                }
            } else if (bodyInsts.size() == 4 &&
                       (bodyInsts[0]->getOpcode() == IROpcode::Mul || bodyInsts[0]->getOpcode() == IROpcode::ShiftLeft) &&
                       bodyInsts[1]->getOpcode() == IROpcode::Add &&
                       bodyInsts[2]->getOpcode() == IROpcode::Add) {
                const auto& m0 = static_cast<const BinaryInst&>(*bodyInsts[0]);
                const auto& b1 = static_cast<const BinaryInst&>(*bodyInsts[1]);
                const auto& b2 = static_cast<const BinaryInst&>(*bodyInsts[2]);
                mulInstPtr = &m0;
                if (accNext.get() == &b1 && ivNext.get() == &b2) {
                    addAccPtr = &b1;
                    addIvPtr = &b2;
                } else if (accNext.get() == &b2 && ivNext.get() == &b1) {
                    addAccPtr = &b2;
                    addIvPtr = &b1;
                }
                if (addAccPtr &&
                    ((addAccPtr->getLhs().get() == accPhi.get() && addAccPtr->getRhs().get() == &m0) ||
                     (addAccPtr->getRhs().get() == accPhi.get() && addAccPtr->getLhs().get() == &m0))) {
                    if (m0.getOpcode() == IROpcode::Mul) {
                        if (m0.getLhs().get() == ivPhi.get() && isLoopInvariantOperand(m0.getRhs().get(), loop, dt)) {
                            coeffVal = m0.getRhs();
                        } else if (m0.getRhs().get() == ivPhi.get() && isLoopInvariantOperand(m0.getLhs().get(), loop, dt)) {
                            coeffVal = m0.getLhs();
                        }
                    } else if (m0.getLhs().get() == ivPhi.get()) {
                        int64_t sh = -1;
                        int64_t maxSh = accTy->isI64() ? 62 : 30;
                        if (matchConstZeroOrInt(m0.getRhs().get(), sh) && sh >= 0 && sh <= maxSh) {
                            coeffVal = ConstantInt::get(int64_t{1} << sh, accTy);
                        }
                    }
                }
            }

            int64_t stepOne = 0;
            bool stepOk = addIvPtr &&
                ((addIvPtr->getLhs().get() == ivPhi.get() && matchConstZeroOrInt(addIvPtr->getRhs().get(), stepOne) && stepOne == 1) ||
                 (addIvPtr->getRhs().get() == ivPhi.get() && matchConstZeroOrInt(addIvPtr->getLhs().get(), stepOne) && stepOne == 1));

            if (coeffVal && stepOk &&
                !hasUsesOutsideLoop(addAccPtr, fn, loop) &&
                !hasUsesOutsideLoop(addIvPtr, fn, loop) &&
                (!mulInstPtr || !hasUsesOutsideLoop(mulInstPtr, fn, loop))) {
                static size_t s_afId = 0;
                const std::string afTag = ".af" + std::to_string(s_afId++);
                auto intTy = ivPhi->getType();
                auto zeroC = ConstantInt::get(0, intTy);
                auto oneC = ConstantInt::get(1, intTy);

                IRBasicBlock* afPos = fn.createBlock("af.pos");
                IRBasicBlock* afEven = fn.createBlock("af.even");
                IRBasicBlock* afOdd = fn.createBlock("af.odd");
                IRBasicBlock* afDone = fn.createBlock("af.done");
                IRBasicBlock* afMerge = fn.createBlock("af.merge");

                auto posGuard = std::make_shared<BinaryInst>(IROpcode::Greater, limitVal, zeroC, Type::getBool(), ".af.gt0" + afTag);
                posGuard->setParent(loop.preheader);
                preInsts.insert(preInsts.end() - 1, posGuard);
                loop.preheader->replaceInstruction(preInsts.size() - 1, std::make_shared<CondBranchInst>(posGuard, afPos, afMerge));

                auto nm1 = std::make_shared<BinaryInst>(IROpcode::Sub, limitVal, oneC, intTy, ".af.nm1" + afTag);
                auto lowBit = std::make_shared<BinaryInst>(IROpcode::BitwiseAnd, limitVal, oneC, intTy, ".af.bit" + afTag);
                auto isEven = std::make_shared<BinaryInst>(IROpcode::Equal, lowBit, zeroC, Type::getBool(), ".af.even" + afTag);
                afPos->appendInstruction(nm1);
                afPos->appendInstruction(lowBit);
                afPos->appendInstruction(isEven);
                afPos->appendInstruction(std::make_shared<CondBranchInst>(isEven, afEven, afOdd));

                auto halfEven = std::make_shared<BinaryInst>(IROpcode::ShiftRight, limitVal, oneC, intTy, ".af.he" + afTag);
                auto triEven = std::make_shared<BinaryInst>(IROpcode::Mul, halfEven, nm1, intTy, ".af.te" + afTag);
                afEven->appendInstruction(halfEven);
                afEven->appendInstruction(triEven);
                afEven->appendInstruction(std::make_shared<BranchInst>(afDone));

                auto halfOdd = std::make_shared<BinaryInst>(IROpcode::ShiftRight, nm1, oneC, intTy, ".af.ho" + afTag);
                auto triOdd = std::make_shared<BinaryInst>(IROpcode::Mul, limitVal, halfOdd, intTy, ".af.to" + afTag);
                afOdd->appendInstruction(halfOdd);
                afOdd->appendInstruction(triOdd);
                afOdd->appendInstruction(std::make_shared<BranchInst>(afDone));

                auto triPhi = std::make_shared<PhiInst>(intTy, ".af.tri" + afTag);
                triPhi->addIncoming(afEven, triEven);
                triPhi->addIncoming(afOdd, triOdd);
                afDone->appendInstruction(triPhi);

                int64_t coeffConst = 0;
                std::shared_ptr<IRValue> scaledVal = triPhi;
                if (!(matchConstZeroOrInt(coeffVal.get(), coeffConst) && coeffConst == 1)) {
                    auto mulScaled = std::make_shared<BinaryInst>(IROpcode::Mul, coeffVal, triPhi, intTy, ".af.sc" + afTag);
                    afDone->appendInstruction(mulScaled);
                    scaledVal = mulScaled;
                }
                auto finalAcc = std::make_shared<BinaryInst>(IROpcode::Add, accInit, scaledVal, intTy, ".af.sum" + afTag);
                afDone->appendInstruction(finalAcc);
                afDone->appendInstruction(std::make_shared<BranchInst>(afMerge));

                auto resAcc = std::make_shared<PhiInst>(intTy, ".af.res" + afTag);
                resAcc->addIncoming(loop.preheader, accInit);
                resAcc->addIncoming(afDone, finalAcc);
                afMerge->appendInstruction(resAcc);
                afMerge->appendInstruction(std::make_shared<BranchInst>(exitBb));

                for (auto& exInst : exitBb->getInstructions()) {
                    if (!exInst || exInst->getOpcode() != IROpcode::Phi) break;
                    auto exPhi = std::static_pointer_cast<PhiInst>(exInst);
                    if (auto inV = exPhi->getIncomingValue(loop.header)) {
                        exPhi->removeIncoming(loop.header);
                        exPhi->addIncoming(afMerge, (inV.get() == accPhi.get()) ? std::shared_ptr<IRValue>(resAcc) : inV);
                    }
                }

                fn.replaceAllUsesWith(accPhi.get(), resAcc);
                ivPhi->clearIncoming();
                accPhi->clearIncoming();
                auto& blocksVec = fn.getBlocks();
                std::erase_if(blocksVec, [&](const std::unique_ptr<IRBasicBlock>& b) {
                    return b.get() == loop.header || b.get() == body;
                });
                fn.invalidateDefUse();
                changed = true;
                break;
            }
        }

        if (!accTy->isI32() && !accTy->isF32() && !accTy->isI64()) continue;

        // Validate body instructions: [gep(base, iv, elemSz), load(gep), add(acc, load), add(iv, 1), br(header)]
        if (bodyInsts.size() != 5) continue;
        if (bodyInsts[0]->getOpcode() != IROpcode::GetElementPtr ||
            bodyInsts[1]->getOpcode() != IROpcode::Load ||
            bodyInsts[2]->getOpcode() != IROpcode::Add ||
            bodyInsts[3]->getOpcode() != IROpcode::Add ||
            bodyInsts[4]->getOpcode() != IROpcode::Br) {
            continue;
        }

        const bool isI64Vec = accTy->isI64();
        const int64_t vecLanes = isI64Vec ? 2 : 4;
        const size_t elemByteSize = isI64Vec ? 8 : 4;

        const auto& gep = static_cast<const GetElementPtrInst&>(*bodyInsts[0]);
        const auto& ld = static_cast<const LoadInst&>(*bodyInsts[1]);
        const auto& addAcc = static_cast<const BinaryInst&>(*bodyInsts[2]);
        const auto& addIv = static_cast<const BinaryInst&>(*bodyInsts[3]);
        const auto& brBack = static_cast<const BranchInst&>(*bodyInsts[4]);
        if (brBack.getTarget() != loop.header) continue;
        if (gep.getElementSize() != elemByteSize || gep.getIndex().get() != ivPhi.get()) continue;
        if (!gep.getBasePtr() || !gep.getBasePtr()->getType()) continue;
        if (!gep.getBasePtr()->getType()->isPointer() && !gep.getBasePtr()->getType()->isArray()) continue;
        if (ld.getPointer().get() != &gep || !ld.getType() || !ld.getType()->isEqual(*accTy)) continue;

        bool validAcc = (addAcc.getLhs().get() == accPhi.get() && addAcc.getRhs().get() == &ld) ||
                        (addAcc.getRhs().get() == accPhi.get() && addAcc.getLhs().get() == &ld);
        if (!validAcc || accNext.get() != &addAcc) continue;

        int64_t stepC = 0;
        bool validStep = (addIv.getLhs().get() == ivPhi.get() && matchConstZeroOrInt(addIv.getRhs().get(), stepC) && stepC == 1) ||
                         (addIv.getRhs().get() == ivPhi.get() && matchConstZeroOrInt(addIv.getLhs().get(), stepC) && stepC == 1);
        if (!validStep || ivNext.get() != &addIv) continue;

        // Avoid re-vectorizing already processed loops
        if (loop.header->isLoopUnrolled()) continue;

        static size_t s_vecId = 0;
        const std::string tag = ".v" + std::to_string(s_vecId++);

        // Overflow-safe SIMD vector pre-loop:
        //   preheader guards `limit >= lanes` -> vecSetup computes `vecBound = limit - lanes` -> vecHdr checks `vecIv <= vecBound`.
        bool isFloat = accTy->isF32();
        auto simdTy = isFloat ? std::shared_ptr<Type>(Type::getF32x4())
                              : (isI64Vec ? std::shared_ptr<Type>(Type::getI64x2())
                                          : std::shared_ptr<Type>(Type::getI32x4()));
        std::string loadFn = isFloat ? "sph_simd_f32x4_load" : (isI64Vec ? "sph_simd_i64x2_load" : "sph_simd_i32x4_load");
        std::string zeroFn = isFloat ? "sph_simd_f32x4_zero" : (isI64Vec ? "sph_simd_i64x2_zero" : "sph_simd_i32x4_zero");
        std::string addFn  = isFloat ? "sph_simd_f32x4_add"  : (isI64Vec ? "sph_simd_i64x2_add"  : "sph_simd_i32x4_add");
        std::string sumFn  = isFloat ? "sph_simd_f32x4_sum"  : (isI64Vec ? "sph_simd_i64x2_sum"  : "sph_simd_i32x4_sum");

        IRBasicBlock* entryBb = fn.getEntryBlock();
        IRBasicBlock* vecSetup = fn.createBlock("vec.setup");
        IRBasicBlock* vecHdr = fn.createBlock("vec.hdr");
        IRBasicBlock* vecBody = fn.createBlock("vec.body");
        IRBasicBlock* vecExit = fn.createBlock("vec.exit");

        auto accVec = std::make_shared<AllocaInst>(simdTy, ".vacc" + tag);
        auto tmpVec = std::make_shared<AllocaInst>(simdTy, ".vtmp" + tag);
        entryBb->insertInstruction(0, accVec);
        entryBb->insertInstruction(1, tmpVec);

        std::shared_ptr<IRValue> basePtr = gep.getBasePtr();
        if (basePtr->getType()->isArray()) {
            auto c = std::make_shared<GetElementPtrInst>(basePtr, ConstantInt::get(0, Type::getI64()), accTy->getSize(), accTy, ".vbase" + tag);
            c->setParent(loop.preheader);
            preInsts.insert(preInsts.end() - 1, c);
            basePtr = c;
        }

        auto ivTy = ivPhi->getType();
        auto lanesC = ConstantInt::get(vecLanes, ivTy);
        auto vecRunGuard = std::make_shared<BinaryInst>(IROpcode::GreaterEqual, limitVal, lanesC, Type::getBool(), ".vguard" + tag);
        vecRunGuard->setParent(loop.preheader);
        preInsts.insert(preInsts.end() - 1, vecRunGuard);
        loop.preheader->replaceInstruction(preInsts.size() - 1, std::make_shared<CondBranchInst>(vecRunGuard, vecSetup, loop.header));

        // vec.setup: zero accumulator and compute overflow-safe vecBound = limitVal - lanes
        auto zeroCall = std::make_shared<CallInst>(zeroFn, std::vector<std::shared_ptr<IRValue>>{accVec}, Type::getVoid(), ".vzero" + tag);
        auto vecBound = std::make_shared<BinaryInst>(IROpcode::Sub, limitVal, lanesC, ivTy, ".vbound" + tag);
        vecSetup->appendInstruction(zeroCall);
        vecSetup->appendInstruction(vecBound);
        vecSetup->appendInstruction(std::make_shared<BranchInst>(vecHdr));

        // vec.hdr: vecIv = phi [0, vecSetup], [vecIvNext, vecBody]; cond = vecIv <= vecBound
        auto vecIv = std::make_shared<PhiInst>(ivTy, ".viv" + tag);
        vecIv->addIncoming(vecSetup, ConstantInt::get(0, ivTy));
        auto vecCond = std::make_shared<BinaryInst>(IROpcode::LessEqual, vecIv, vecBound, Type::getBool(), ".vcond" + tag);
        auto vecHdrBr = std::make_shared<CondBranchInst>(vecCond, vecBody, vecExit);
        vecHdr->appendInstruction(vecIv);
        vecHdr->appendInstruction(vecCond);
        vecHdr->appendInstruction(vecHdrBr);

        // vec.body: elemPtr = gep(basePtr, vecIv, elemByteSize); load tmpVec; simd_add; vecIvNext = vecIv + lanes
        auto elemPtr = std::make_shared<GetElementPtrInst>(basePtr, vecIv, elemByteSize, accTy, ".velem" + tag);
        auto loadCall = std::make_shared<CallInst>(loadFn, std::vector<std::shared_ptr<IRValue>>{tmpVec, elemPtr}, Type::getVoid(), ".vld" + tag);
        auto addCall = std::make_shared<CallInst>(addFn, std::vector<std::shared_ptr<IRValue>>{accVec, accVec, tmpVec}, Type::getVoid(), ".vadd" + tag);
        auto vecIvNext = std::make_shared<BinaryInst>(IROpcode::Add, vecIv, lanesC, ivTy, ".viv.next" + tag);
        vecIv->addIncoming(vecBody, vecIvNext);
        vecBody->appendInstruction(elemPtr);
        vecBody->appendInstruction(loadCall);
        vecBody->appendInstruction(addCall);
        vecBody->appendInstruction(vecIvNext);
        vecBody->appendInstruction(std::make_shared<BranchInst>(vecHdr));

        // vec.exit: vsum = simd_sum(accVec); mergedAcc = accInit + vsum; br scalar loop.header
        auto sumCall = std::make_shared<CallInst>(sumFn, std::vector<std::shared_ptr<IRValue>>{accVec}, accTy, ".vsum" + tag);
        auto mergedAcc = std::make_shared<BinaryInst>(IROpcode::Add, accInit, sumCall, accTy, ".vacc.init" + tag);
        vecExit->appendInstruction(sumCall);
        vecExit->appendInstruction(mergedAcc);
        vecExit->appendInstruction(std::make_shared<BranchInst>(loop.header));

        // Add incoming edges from vecExit to scalar loop header Phis (keeping preheader edges for < 4 path)
        for (const auto& hi : loop.header->getInstructions()) {
            if (hi->getOpcode() != IROpcode::Phi) break;
            auto phi = std::static_pointer_cast<PhiInst>(hi);
            std::shared_ptr<IRValue> preVal = phi->getIncomingValue(loop.preheader);
            if (phi.get() == ivPhi.get()) {
                phi->addIncoming(vecExit, vecIv);
            } else if (phi.get() == accPhi.get()) {
                phi->addIncoming(vecExit, mergedAcc);
            } else if (preVal) {
                phi->addIncoming(vecExit, preVal);
            }
        }

        loop.header->setLoopUnrolled(true);
        changed = true;
        break;
    }

    if (changed) fn.invalidateDefUse();
    return changed;
}

} // namespace sph
