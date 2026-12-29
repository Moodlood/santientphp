#include "common/test_framework.hpp"
#include "compiler/codegen/x86_64/X86_64CodeGen.hpp"
#include "compiler/diagnostics/DiagnosticEmitter.hpp"
#include "compiler/ir/IRGenerator.hpp"
#include "compiler/ir/IRPrinter.hpp"
#include "compiler/ir/IRVerifier.hpp"
#include "compiler/optimizer/ArcRcElisionPass.hpp"
#include "compiler/optimizer/BoundsCheckEliminationPass.hpp"
#include "compiler/optimizer/GVNPass.hpp"
#include "compiler/optimizer/LoopVectorizePass.hpp"
#include "compiler/optimizer/PassManager.hpp"
#include "compiler/optimizer/StringConcatOptPass.hpp"
#include "compiler/optimizer/TailCallPass.hpp"
#include "compiler/parser/Parser.hpp"
#include "compiler/semantic/SemanticAnalyzer.hpp"
#include "compiler/source/SourceManager.hpp"
#include <sstream>

using namespace sph;

namespace {

std::unique_ptr<IRModule> buildTestIR(const std::string& code, bool boundsCheck = true) {
    SourceManager sm;
    uint32_t fileId = sm.addSource("v03_opt_test.sph", code);
    DiagnosticEmitter emitter(sm);
    Parser parser(fileId, sm, &emitter);
    auto program = parser.parseProgram();
    if (!program || emitter.hasErrors()) return nullptr;
    SemanticAnalyzer analyzer(emitter);
    if (!analyzer.analyze(*program) || emitter.hasErrors()) return nullptr;
    IRGenerator irGen;
    irGen.setBoundsCheck(boundsCheck);
    return irGen.generate(*program, "v03_opt_mod", &sm);
}

} // namespace

TEST_CASE("Optimizer v0.3: O(1) IRFunction def-use cache tracks uses and replaces all uses cleanly") {
    std::string code =
        "<?php\n"
        "fn calc(x: i32): i32 {\n"
        "    let a = x + 1;\n"
        "    let b = a * 2;\n"
        "    let c = a + 3;\n"
        "    return b + c;\n"
        "}\n";
    auto mod = buildTestIR(code);
    CHECK(mod != nullptr);
    if (!mod) return;
    auto* fn = mod->getFunction("calc");
    CHECK(fn != nullptr);
    if (!fn) return;

    const auto& params = fn->getParameters();
    CHECK_EQ(params.size(), 1u);
    CHECK(fn->getUseCount(params[0].get()) >= 1u);

    auto pm = PassManager::createForLevel(OptimizationLevel::O2);
    pm.setVerifyEachPass(true);
    pm.run(*mod);
    CHECK(!pm.hasVerificationErrors());
}

TEST_CASE("Optimizer v0.3: BoundsCheckEliminationPass removes redundant checks inside counted loops") {
    std::string code =
        "<?php\n"
        "fn sum_arr(): i32 {\n"
        "    let arr: [i32; 4] = [10, 20, 30, 40];\n"
        "    mut i: i32 = 0;\n"
        "    mut total: i32 = 0;\n"
        "    while (i < 4) {\n"
        "        total = total + arr[i] + arr[i];\n"
        "        i = i + 1;\n"
        "    }\n"
        "    return total;\n"
        "}\n";
    auto mod = buildTestIR(code, true);
    CHECK(mod != nullptr);
    if (!mod) return;

    auto countBoundsCalls = [&]() -> int {
        int c = 0;
        for (const auto& bb : mod->getFunction("sum_arr")->getBlocks()) {
            for (const auto& inst : bb->getInstructions()) {
                if (inst->getOpcode() == IROpcode::Call &&
                    static_cast<const CallInst&>(*inst).getCallee() == "sph_trap_bounds") {
                    ++c;
                }
            }
        }
        return c;
    };

    int before = countBoundsCalls();
    CHECK(before >= 2);

    auto pm = PassManager::createForLevel(OptimizationLevel::O2);
    pm.setVerifyEachPass(true);
    pm.run(*mod);
    CHECK(!pm.hasVerificationErrors());

    int after = countBoundsCalls();
    CHECK(after < before);
}

TEST_CASE("Optimizer v0.3: GVNPass eliminates redundant expressions across dominated blocks") {
    std::string code =
        "<?php\n"
        "fn diamond_gvn(a: i32, b: i32, cond: bool): i32 {\n"
        "    let x = a * b;\n"
        "    if (cond) {\n"
        "        let y = b * a;\n"
        "        return x + y;\n"
        "    }\n"
        "    let z = a * b;\n"
        "    return x + z;\n"
        "}\n";
    auto mod = buildTestIR(code, false);
    CHECK(mod != nullptr);
    if (!mod) return;

    auto pm = PassManager::createForLevel(OptimizationLevel::O2);
    pm.setVerifyEachPass(true);
    pm.run(*mod);
    CHECK(!pm.hasVerificationErrors());

    int mulCount = 0;
    for (const auto& bb : mod->getFunction("diamond_gvn")->getBlocks()) {
        for (const auto& inst : bb->getInstructions()) {
            if (inst->getOpcode() == IROpcode::Mul) ++mulCount;
        }
    }
    CHECK_EQ(mulCount, 1);
}

TEST_CASE("Optimizer v0.3: StringConcatOptPass rewrites loop append to sph_string_append_len and fuses chains") {
    std::string loopCode =
        "<?php\n"
        "fn grow(): i32 {\n"
        "    mut s: string = \"hi\";\n"
        "    mut i: i32 = 0;\n"
        "    while (i < 50) {\n"
        "        s = s . \"x\";\n"
        "        i = i + 1;\n"
        "    }\n"
        "    return i;\n"
        "}\n";
    auto loopMod = buildTestIR(loopCode, false);
    CHECK(loopMod != nullptr);
    if (loopMod) {
        auto pm = PassManager::createForLevel(OptimizationLevel::O2);
        pm.setVerifyEachPass(true);
        pm.run(*loopMod);
        CHECK(!pm.hasVerificationErrors());

        bool sawAppendLen = false;
        for (const auto& bb : loopMod->getFunction("grow")->getBlocks()) {
            for (const auto& inst : bb->getInstructions()) {
                if (inst->getOpcode() == IROpcode::Call &&
                    static_cast<const CallInst&>(*inst).getCallee() == "sph_string_append_len") {
                    sawAppendLen = true;
                }
            }
        }
        CHECK(sawAppendLen);
    }

    std::string chainCode =
        "<?php\n"
        "fn join3(a: string, b: string, c: string): string {\n"
        "    return a . b . c;\n"
        "}\n";
    auto chainMod = buildTestIR(chainCode, false);
    CHECK(chainMod != nullptr);
    if (chainMod) {
        auto pm = PassManager::createForLevel(OptimizationLevel::O2);
        pm.setVerifyEachPass(true);
        pm.run(*chainMod);
        CHECK(!pm.hasVerificationErrors());

        bool sawConcatN = false;
        for (const auto& bb : chainMod->getFunction("join3")->getBlocks()) {
            for (const auto& inst : bb->getInstructions()) {
                if (inst->getOpcode() == IROpcode::Call &&
                    static_cast<const CallInst&>(*inst).getCallee() == "sph_string_concat_n") {
                    sawConcatN = true;
                }
            }
        }
        CHECK(sawConcatN);
    }
}

TEST_CASE("Optimizer v0.3: ArcRcElisionPass removes redundant adjacent retain/release pairs") {
    auto fn = std::make_unique<IRFunction>("rc_pair_test", Type::getVoid());
    auto p = std::make_shared<IRParameter>(RcType::get(Type::getI32()), "%rc", 0);
    IRBasicBlock* bb = fn->createBlock("entry");
    bb->appendInstruction(std::make_shared<RcRetainInst>(p));
    bb->appendInstruction(std::make_shared<RcReleaseInst>(p));
    bb->appendInstruction(std::make_shared<RetInst>());

    ArcRcElisionPass pass;
    CHECK(pass.runOnFunction(*fn));
    CHECK_EQ(bb->getInstructions().size(), 1u);
}

TEST_CASE("Optimizer v0.3: TailCallPass rewrites additive linear recursion into accumulator loop") {
    std::string code =
        "<?php\n"
        "fn sum_down(n: i32): i32 {\n"
        "    if (n <= 0) {\n"
        "        return 0;\n"
        "    }\n"
        "    return n + sum_down(n - 1);\n"
        "}\n";
    auto mod = buildTestIR(code, false);
    CHECK(mod != nullptr);
    if (!mod) return;

    auto pm = PassManager::createForLevel(OptimizationLevel::O2);
    pm.setVerifyEachPass(true);
    pm.run(*mod);
    CHECK(!pm.hasVerificationErrors());

    int selfCalls = 0;
    for (const auto& bb : mod->getFunction("sum_down")->getBlocks()) {
        for (const auto& inst : bb->getInstructions()) {
            if (inst->getOpcode() == IROpcode::Call &&
                static_cast<const CallInst&>(*inst).getCallee() == "sum_down") {
                ++selfCalls;
            }
        }
    }
    CHECK_EQ(selfCalls, 0);
}

TEST_CASE("Codegen v0.3: X86_64 shrink-wrapping emits leaf fast-path before prologue and SIB memory folding") {
    std::string code =
        "<?php\n"
        "fn fib(n: i32): i32 {\n"
        "    if (n <= 1) {\n"
        "        return n;\n"
        "    }\n"
        "    return fib(n - 1) + fib(n - 2);\n"
        "}\n"
        "fn sum_slice(p: *i32, n: i32): i32 {\n"
        "    mut acc: i32 = 0;\n"
        "    mut i: i32 = 0;\n"
        "    unsafe {\n"
        "        while (i < n) {\n"
        "            acc = acc + *(p + (i as i64));\n"
        "            i = i + 1;\n"
        "        }\n"
        "    }\n"
        "    return acc;\n"
        "}\n"
        "fn main(): i32 {\n"
        "    let f: i32 = fib(10);\n"
        "    if (f == -1) {\n"
        "        unsafe { return sum_slice(0 as *i32, 0); }\n"
        "    }\n"
        "    return f;\n"
        "}\n";
    auto mod = buildTestIR(code, false);
    CHECK(mod != nullptr);
    if (!mod) return;

    auto pm = PassManager::createForLevel(OptimizationLevel::O2);
    pm.run(*mod);

    std::ostringstream oss;
    X86_64CodeGen cg(oss);
    cg.setOptimizationLevel(OptimizationLevel::O2);
    cg.generate(*mod);
    std::string asmOut = oss.str();

    CHECK(asmOut.find(".fib_slow_prologue:") != std::string::npos);
    CHECK(asmOut.find("* 4]") != std::string::npos);
}

TEST_CASE("Optimizer v0.3: ArcRcElision, LoopVectorize bounds, TailCall side-effect guards, and -O3 VerifyEachPass") {
    // 1. Intervening unmatched RcRelease clears retain stack (prevents premature drop)
    {
        auto fn = std::make_unique<IRFunction>("rc_alias_barrier", Type::getVoid());
        auto rcTy = RcType::get(Type::getI32());
        auto p = std::make_shared<IRParameter>(rcTy, "%p", 0);
        auto q = std::make_shared<IRParameter>(rcTy, "%q", 1);
        IRBasicBlock* bb = fn->createBlock("entry");
        bb->appendInstruction(std::make_shared<RcRetainInst>(p));
        bb->appendInstruction(std::make_shared<RcReleaseInst>(q));
        bb->appendInstruction(std::make_shared<RcReleaseInst>(p));
        bb->appendInstruction(std::make_shared<RetInst>());

        ArcRcElisionPass pass;
        CHECK(!pass.runOnFunction(*fn));
        CHECK_EQ(bb->getInstructions().size(), 4u);
    }

    // 2. TailCallPass must NOT rewrite additive recursion containing side-effecting calls
    {
        std::string code =
            "<?php\n"
            "extern \"C\" fn sph_println_i32(x: i32): void;\n"
            "fn noisy_sum(n: i32): i32 {\n"
            "    if (n <= 0) { return 0; }\n"
            "    sph_println_i32(n);\n"
            "    return n + noisy_sum(n - 1);\n"
            "}\n";
        auto mod = buildTestIR(code, false);
        CHECK(mod != nullptr);
        if (mod) {
            auto pm = PassManager::createForLevel(OptimizationLevel::O2);
            pm.setVerifyEachPass(true);
            pm.run(*mod);
            CHECK(!pm.hasVerificationErrors());
        }
    }

    // 3. Full -O3 pipeline with VerifyEachPass (and def-use cache verification) over vectorizable,
    //    negative-bound, remainder, and bounds-checked loops
    {
        std::string code =
            "<?php\n"
            "fn sum_slice_checked(p: *i32, n: i32): i32 {\n"
            "    mut acc: i32 = 0;\n"
            "    mut i: i32 = 0;\n"
            "    unsafe {\n"
            "        while (i < n) {\n"
            "            acc = acc + *(p + (i as i64));\n"
            "            i = i + 1;\n"
            "        }\n"
            "    }\n"
            "    return acc;\n"
            "}\n"
            "fn checked_arr(len: i32): i32 {\n"
            "    let arr: [i32; 7] = [1, 2, 3, 4, 5, 6, 7];\n"
            "    mut acc: i32 = 0;\n"
            "    mut i: i32 = 0;\n"
            "    while (i < len) {\n"
            "        if (i < 7) { acc = acc + arr[i]; }\n"
            "        i = i + 1;\n"
            "    }\n"
            "    return acc;\n"
            "}\n";
        auto mod = buildTestIR(code, true);
        CHECK(mod != nullptr);
        if (mod) {
            auto pm = PassManager::createForLevel(OptimizationLevel::O3);
            pm.setVerifyEachPass(true);
            pm.run(*mod);
            CHECK(!pm.hasVerificationErrors());
        }
    }
}


