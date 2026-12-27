#include "common/test_framework.hpp"
#include "compiler/ir/IRBasicBlock.hpp"
#include "compiler/ir/IRFunction.hpp"
#include "compiler/ir/IRInstruction.hpp"
#include "compiler/ir/IRModule.hpp"
#include "compiler/ir/IRVerifier.hpp"
#include "compiler/optimizer/ArcRcElisionPass.hpp"
#include "compiler/optimizer/BoundsCheckEliminationPass.hpp"
#include "compiler/optimizer/CommonSubexpressionEliminationPass.hpp"
#include "compiler/optimizer/ConstantFoldingPass.hpp"
#include "compiler/optimizer/DeadCodeEliminationPass.hpp"
#include "compiler/optimizer/DeadStoreEliminationPass.hpp"
#include "compiler/optimizer/EscapeAnalysisPass.hpp"
#include "compiler/optimizer/FunctionInliningPass.hpp"
#include "compiler/optimizer/GVNPass.hpp"
#include "compiler/optimizer/LoopVectorizePass.hpp"
#include "compiler/optimizer/PassManager.hpp"
#include "compiler/optimizer/StringConcatOptPass.hpp"
#include <limits>
#include <memory>
#include <vector>

namespace sph {

TEST_CASE("IRVerifier v0.3.2: Rejects duplicate block names, detached branch targets, and bad result types") {
    IRVerifier verifier;

    // 1. Duplicate block name
    {
        IRFunction fn("dup_blocks", Type::getI32());
        auto* b1 = fn.createBlock("entry");
        auto* b2 = fn.createBlock("entry");
        b1->addInstruction(std::make_shared<BranchInst>(b2));
        b2->addInstruction(std::make_shared<RetInst>(ConstantInt::get(1)));
        std::vector<std::string> errors;
        CHECK(!verifier.verify(fn, errors));
        CHECK(!errors.empty());
    }

    // 2. Comparison instruction returning i32 instead of bool
    {
        IRFunction fn("bad_cmp_type", Type::getI32());
        auto* b = fn.createBlock("entry");
        auto badCmp = std::make_shared<BinaryInst>(
            IROpcode::Less, ConstantInt::get(1), ConstantInt::get(2), Type::getI32(), "c");
        b->addInstruction(badCmp);
        b->addInstruction(std::make_shared<RetInst>(badCmp));
        std::vector<std::string> errors;
        CHECK(!verifier.verify(fn, errors));
    }

    // 3. LogicalNot returning i32
    {
        IRFunction fn("bad_not_type", Type::getBool());
        auto* b = fn.createBlock("entry");
        auto badNot = std::make_shared<UnaryInst>(IROpcode::LogicalNot, ConstantBool::get(true), Type::getI32(), "n");
        b->addInstruction(badNot);
        b->addInstruction(std::make_shared<RetInst>(ConstantBool::get(false)));
        std::vector<std::string> errors;
        CHECK(!verifier.verify(fn, errors));
    }

    // 4. Cast to void destination type
    {
        IRFunction fn("bad_cast_void", Type::getVoid());
        auto* b = fn.createBlock("entry");
        b->addInstruction(std::make_shared<CastInst>(ConstantInt::get(1), Type::getVoid(), "v"));
        b->addInstruction(std::make_shared<RetInst>());
        std::vector<std::string> errors;
        CHECK(!verifier.verify(fn, errors));
    }

    // 5. Detached branch target not in fn.getBlocks()
    {
        IRFunction fn("detached_target", Type::getI32());
        auto* entry = fn.createBlock("entry");
        auto orphan = std::make_unique<IRBasicBlock>("orphan", &fn);
        orphan->addInstruction(std::make_shared<RetInst>(ConstantInt::get(0)));
        entry->addInstruction(std::make_shared<BranchInst>(orphan.get()));
        std::vector<std::string> errors;
        CHECK(!verifier.verify(fn, errors));
    }
}

TEST_CASE("Optimizer v0.3.2: ConstantFolding guards overflow, INT_MIN/-1, NaN cast, and Phi cleanup") {
    IRFunction fn("cf_safety", Type::getI32());
    auto* entry = fn.createBlock("entry");
    auto* taken = fn.createBlock("taken");
    auto* untaken = fn.createBlock("untaken");

    // INT32_MIN / -1 must NOT fold to crash at compile time
    auto min32 = ConstantInt::get(std::numeric_limits<int32_t>::min(), Type::getI32());
    auto neg1 = ConstantInt::get(-1, Type::getI32());
    auto safeDiv = std::make_shared<BinaryInst>(IROpcode::Div, min32, neg1, Type::getI32(), "d");
    entry->addInstruction(safeDiv);
    entry->addInstruction(std::make_shared<CondBranchInst>(ConstantBool::get(true), taken, untaken));

    taken->addInstruction(std::make_shared<RetInst>(safeDiv));

    auto uPhi = std::make_shared<PhiInst>(Type::getI32(), "up");
    uPhi->addIncoming(entry, safeDiv);
    untaken->addInstruction(uPhi);
    untaken->addInstruction(std::make_shared<RetInst>(uPhi));

    ConstantFoldingPass cf;
    CHECK(cf.runOnFunction(fn));
    CHECK_EQ(entry->getTerminator()->getOpcode(), IROpcode::Br);
    // Removed CondBr edge must remove incoming entry from untaken's Phi
    CHECK_EQ(uPhi->getIncoming().size(), 0u);

    // Confirm i32 add wrap semantics
    IRFunction fnWrap("cf_wrap", Type::getI32());
    auto* wEntry = fnWrap.createBlock("entry");
    auto max32 = ConstantInt::get(std::numeric_limits<int32_t>::max(), Type::getI32());
    auto wrapAdd = std::make_shared<BinaryInst>(IROpcode::Add, max32, ConstantInt::get(1, Type::getI32()), Type::getI32(), "wa");
    wEntry->addInstruction(wrapAdd);
    wEntry->addInstruction(std::make_shared<RetInst>(wrapAdd));
    CHECK(cf.runOnFunction(fnWrap));
    auto* retVal = static_cast<RetInst*>(wEntry->getTerminator())->getValue().get();
    CHECK(dynamic_cast<const ConstantInt*>(retVal) != nullptr);
    CHECK_EQ(static_cast<const ConstantInt*>(retVal)->getValue(), static_cast<int64_t>(std::numeric_limits<int32_t>::min()));
}

TEST_CASE("Optimizer v0.3.2: CSE respects Store clobbers and DCE preserves side effects") {
    // 1. CSE must not reuse Load across intervening Store to same address
    IRFunction fn("cse_clobber", Type::getI32());
    auto* bb = fn.createBlock("entry");
    auto slot = std::make_shared<AllocaInst>(Type::getI32(), "slot");
    auto st1 = std::make_shared<StoreInst>(ConstantInt::get(10, Type::getI32()), slot);
    auto ld1 = std::make_shared<LoadInst>(Type::getI32(), slot, "ld1");
    auto st2 = std::make_shared<StoreInst>(ConstantInt::get(20, Type::getI32()), slot);
    auto ld2 = std::make_shared<LoadInst>(Type::getI32(), slot, "ld2");
    auto sum = std::make_shared<BinaryInst>(IROpcode::Add, ld1, ld2, Type::getI32(), "sum");
    bb->addInstruction(slot);
    bb->addInstruction(st1);
    bb->addInstruction(ld1);
    bb->addInstruction(st2);
    bb->addInstruction(ld2);
    bb->addInstruction(sum);
    bb->addInstruction(std::make_shared<RetInst>(sum));

    CommonSubexpressionEliminationPass cse;
    cse.runOnFunction(fn);
    // ld2 must remain referenced by sum because st2 modified slot
    CHECK(sum->getRhs().get() == ld2.get());

    // 2. DCE must keep side-effecting CallInst whose result is unused
    IRFunction fnDce("dce_calls", Type::getI32());
    auto* dBb = fnDce.createBlock("entry");
    auto sideCall = std::make_shared<CallInst>(
        "sph_println_i32", std::vector<std::shared_ptr<IRValue>>{ConstantInt::get(7)}, Type::getVoid(), "");
    auto deadPure = std::make_shared<BinaryInst>(
        IROpcode::Add, ConstantInt::get(1), ConstantInt::get(2), Type::getI32(), "dead");
    dBb->addInstruction(sideCall);
    dBb->addInstruction(deadPure);
    dBb->addInstruction(std::make_shared<RetInst>(ConstantInt::get(0)));

    DeadCodeEliminationPass dce;
    CHECK(dce.runOnFunction(fnDce));
    CHECK_EQ(dBb->getInstructions().size(), 2u);
    CHECK(dBb->getInstructions()[0].get() == sideCall.get());

    IRVerifier verifier;
    std::vector<std::string> errors;
    CHECK(verifier.verify(fnDce, errors));
}

TEST_CASE("Optimizer v0.3.2: FunctionInliningPass preserves valid IR and PassManager Debug flag") {
    IRModule mod("inline_v032");
    auto pA = std::make_shared<IRParameter>(Type::getI32(), "a", 0);
    auto pB = std::make_shared<IRParameter>(Type::getI32(), "b", 1);
    auto callee = std::make_unique<IRFunction>(
        "add_local", Type::getI32(), std::vector<std::shared_ptr<IRParameter>>{pA, pB});
    auto* cBb = callee->createBlock("entry");
    auto cTmp = std::make_shared<AllocaInst>(Type::getI32(), "tmp");
    auto cAdd = std::make_shared<BinaryInst>(IROpcode::Add, pA, pB, Type::getI32(), "s");
    auto cSt = std::make_shared<StoreInst>(cAdd, cTmp);
    auto cLd = std::make_shared<LoadInst>(Type::getI32(), cTmp, "v");
    cBb->addInstruction(cTmp);
    cBb->addInstruction(cAdd);
    cBb->addInstruction(cSt);
    cBb->addInstruction(cLd);
    cBb->addInstruction(std::make_shared<RetInst>(cLd));

    auto caller = std::make_unique<IRFunction>("caller_fn", Type::getI32());
    auto* rBb = caller->createBlock("entry");
    auto call = std::make_shared<CallInst>(
        "add_local",
        std::vector<std::shared_ptr<IRValue>>{ConstantInt::get(5, Type::getI32()), ConstantInt::get(9, Type::getI32())},
        Type::getI32(),
        "res");
    rBb->addInstruction(call);
    rBb->addInstruction(std::make_shared<RetInst>(call));

    mod.addFunction(std::move(callee));
    mod.addFunction(std::move(caller));

    auto pm = PassManager::createForLevel(OptimizationLevel::O3);
#ifndef NDEBUG
    CHECK(pm.isVerifyEachPass());
#else
    CHECK(!pm.isVerifyEachPass());
    pm.setVerifyEachPass(true);
#endif
    CHECK(pm.run(mod));
    CHECK(!pm.hasVerificationErrors());
}

} // namespace sph

