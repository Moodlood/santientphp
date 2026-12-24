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

} // namespace

bool LoopVectorizePass::runOnFunction(IRFunction& fn) {
    if (fn.getBlocks().size() < 3) return false;

    DominatorTree dt(fn);
    auto loops = findNaturalLoops(fn, dt);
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
        if (!accTy || (!accTy->isI32() && !accTy->isF32())) continue;

        // Validate IV init == 0 and acc init
        auto ivInit = ivPhi->getIncomingValue(loop.preheader);
        auto ivNext = ivPhi->getIncomingValue(body);
        auto accInit = accPhi->getIncomingValue(loop.preheader);
        auto accNext = accPhi->getIncomingValue(body);
        if (!ivInit || !ivNext || !accInit || !accNext) continue;

        int64_t startIdx = -1;
        if (!matchConstZeroOrInt(ivInit.get(), startIdx) || startIdx != 0) continue;

        // Validate body instructions: [gep(base, iv, 4), load(gep), add(acc, load), add(iv, 1), br(header)]
        const auto& bodyInsts = body->getInstructions();
        if (bodyInsts.size() != 5) continue;
        if (bodyInsts[0]->getOpcode() != IROpcode::GetElementPtr ||
            bodyInsts[1]->getOpcode() != IROpcode::Load ||
            bodyInsts[2]->getOpcode() != IROpcode::Add ||
            bodyInsts[3]->getOpcode() != IROpcode::Add ||
            bodyInsts[4]->getOpcode() != IROpcode::Br) {
            continue;
        }

        const auto& gep = static_cast<const GetElementPtrInst&>(*bodyInsts[0]);
        const auto& ld = static_cast<const LoadInst&>(*bodyInsts[1]);
        const auto& addAcc = static_cast<const BinaryInst&>(*bodyInsts[2]);
        const auto& addIv = static_cast<const BinaryInst&>(*bodyInsts[3]);
        const auto& brBack = static_cast<const BranchInst&>(*bodyInsts[4]);
        if (brBack.getTarget() != loop.header) continue;
        if (gep.getElementSize() != 4 || gep.getIndex().get() != ivPhi.get()) continue;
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

        // Verify preheader ends with unconditional jump to loop.header and no extra Phis in header expect preheader
        auto& preInsts = loop.preheader->getInstructions();
        if (preInsts.empty() || preInsts.back()->getOpcode() != IROpcode::Br) continue;
        if (static_cast<const BranchInst&>(*preInsts.back()).getTarget() != loop.header) continue;

        static size_t s_vecId = 0;
        const std::string tag = ".v" + std::to_string(s_vecId++);

        // Overflow-safe 4-wide SIMD vector pre-loop:
        //   preheader guards `limit >= 4` -> vecSetup computes `vecBound = limit - 4` -> vecHdr checks `vecIv <= vecBound`.
        //   Since `limit >= 4`, `limit - 4` never underflows and `vecIv + 4 <= limit` never overflows even at INT32_MAX/INT64_MAX.
        bool isFloat = accTy->isF32();
        auto simdTy = isFloat ? std::shared_ptr<Type>(Type::getF32x4())
                              : std::shared_ptr<Type>(Type::getI32x4());
        std::string loadFn = isFloat ? "sph_simd_f32x4_load" : "sph_simd_i32x4_load";
        std::string zeroFn = isFloat ? "sph_simd_f32x4_zero" : "sph_simd_i32x4_zero";
        std::string addFn = isFloat ? "sph_simd_f32x4_add" : "sph_simd_i32x4_add";
        std::string sumFn = isFloat ? "sph_simd_f32x4_sum" : "sph_simd_i32x4_sum";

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
        auto fourC = ConstantInt::get(4, ivTy);
        auto vecRunGuard = std::make_shared<BinaryInst>(IROpcode::GreaterEqual, limitVal, fourC, Type::getBool(), ".vguard" + tag);
        vecRunGuard->setParent(loop.preheader);
        preInsts.insert(preInsts.end() - 1, vecRunGuard);
        loop.preheader->replaceInstruction(preInsts.size() - 1, std::make_shared<CondBranchInst>(vecRunGuard, vecSetup, loop.header));

        // vec.setup: zero accumulator and compute overflow-safe vecBound = limitVal - 4
        auto zeroCall = std::make_shared<CallInst>(zeroFn, std::vector<std::shared_ptr<IRValue>>{accVec}, Type::getVoid(), ".vzero" + tag);
        auto vecBound = std::make_shared<BinaryInst>(IROpcode::Sub, limitVal, fourC, ivTy, ".vbound" + tag);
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

        // vec.body: elemPtr = gep(basePtr, vecIv, 4); load tmpVec; simd_add; vecIvNext = vecIv + 4
        auto elemPtr = std::make_shared<GetElementPtrInst>(basePtr, vecIv, 4, accTy, ".velem" + tag);
        auto loadCall = std::make_shared<CallInst>(loadFn, std::vector<std::shared_ptr<IRValue>>{tmpVec, elemPtr}, Type::getVoid(), ".vld" + tag);
        auto addCall = std::make_shared<CallInst>(addFn, std::vector<std::shared_ptr<IRValue>>{accVec, accVec, tmpVec}, Type::getVoid(), ".vadd" + tag);
        auto vecIvNext = std::make_shared<BinaryInst>(IROpcode::Add, vecIv, fourC, ivTy, ".viv.next" + tag);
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
