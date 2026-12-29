#include "common/test_framework.hpp"
#include "compiler/codegen/llvm/LLVMEmitter.hpp"
#include "compiler/codegen/x86_64/X86_64CodeGen.hpp"
#include "compiler/diagnostics/DiagnosticEmitter.hpp"
#include "compiler/ir/IRGenerator.hpp"
#include "compiler/ir/IRInterpreter.hpp"
#include "compiler/ir/IRVerifier.hpp"
#include "compiler/optimizer/PassManager.hpp"
#include "compiler/parser/Parser.hpp"
#include "compiler/semantic/SemanticAnalyzer.hpp"
#include "compiler/source/SourceManager.hpp"
#include <sstream>
#include <string>

namespace sph {

namespace {

std::unique_ptr<IRModule> compileProgramToOptimizedIR(const std::string& src, OptimizationLevel opt,
                                                    bool boundsCheck = true) {
    SourceManager sm;
    uint32_t fid = sm.addSource("v034_opt.sph", src);
    DiagnosticEmitter emitter(sm, nullptr);
    Parser parser(fid, sm, &emitter);
    auto prog = parser.parseProgram();
    if (!prog || emitter.hasErrors()) return nullptr;
    SemanticAnalyzer sem(emitter);
    if (!sem.analyze(*prog) || emitter.hasErrors()) return nullptr;
    IRGenerator irGen;
    irGen.setBoundsCheck(boundsCheck);
    auto mod = irGen.generate(*prog, "v034_opt.sph", &sm);
    if (!mod) return nullptr;
    if (opt != OptimizationLevel::O0) {
        auto pm = PassManager::createForLevel(opt);
        pm.setVerifyEachPass(true);
        pm.run(*mod);
        if (pm.hasVerificationErrors()) return nullptr;
    }
    std::vector<std::string> errs;
    IRVerifier ver;
    if (!ver.verify(*mod, errs)) return nullptr;
    return mod;
}

} // namespace

TEST_CASE("Optimizer v0.3.4: Pre-optimization GlobalDCE prunes dead functions at -O1 and -O3") {
    const std::string src =
        "<?php\n"
        "fn dead_helper_a(x: i64): i64 { return x * 17 + 9; }\n"
        "fn dead_helper_b(x: i64): i64 { return dead_helper_a(x) - 3; }\n"
        "fn live_add(a: i32, b: i32): i32 { return a + b; }\n"
        "fn main(): i32 { return live_add(19, 23); }\n";

    auto modO1 = compileProgramToOptimizedIR(src, OptimizationLevel::O1);
    CHECK(modO1 != nullptr);
    if (modO1) {
        CHECK(modO1->getFunction("main") != nullptr);
        CHECK(modO1->getFunction("dead_helper_a") == nullptr);
        CHECK(modO1->getFunction("dead_helper_b") == nullptr);
    }

    auto modO3 = compileProgramToOptimizedIR(src, OptimizationLevel::O3, false);
    CHECK(modO3 != nullptr);
    if (modO3) {
        CHECK(modO3->getFunction("main") != nullptr);
        CHECK(modO3->getFunction("dead_helper_a") == nullptr);
        CHECK(modO3->getFunction("dead_helper_b") == nullptr);
    }
}

TEST_CASE("Optimizer v0.3.4: Affine induction sum folding matches -O0 across zero, odd, even, and negative coefficients") {
    const std::string src =
        "<?php\n"
        "fn sum_scaled(n: i64, coeff: i64): i64 {\n"
        "    let mut acc: i64 = 100;\n"
        "    let mut k: i64 = 0;\n"
        "    while (k < n) {\n"
        "        acc = acc + coeff * k;\n"
        "        k = k + 1;\n"
        "    }\n"
        "    return acc;\n"
        "}\n"
        "fn main(): i32 {\n"
        "    let a: i64 = sum_scaled(0, 99);\n"
        "    let b: i64 = sum_scaled(1, -7);\n"
        "    let c: i64 = sum_scaled(200, 13);\n"
        "    let d: i64 = sum_scaled(201, -5);\n"
        "    if (a == 100 && b == 100 && c == 258800 && d == -100400) {\n"
        "        return 42;\n"
        "    }\n"
        "    return 1;\n"
        "}\n";

    auto modO0 = compileProgramToOptimizedIR(src, OptimizationLevel::O0);
    auto modO3 = compileProgramToOptimizedIR(src, OptimizationLevel::O3, false);
    CHECK(modO0 != nullptr);
    CHECK(modO3 != nullptr);
    if (!modO0 || !modO3) return;

    IRInterpreter interp;
    auto r0 = interp.execute(*modO0);
    auto r3 = interp.execute(*modO3);
    CHECK(r0.success);
    CHECK(r3.success);
    CHECK_EQ(r0.exitCode, 42);
    CHECK_EQ(r3.exitCode, 42);
}

TEST_CASE("Optimizer v0.3.4: i64 array reduction vectorizes with i64x2 paddq and LLVMEmitter declares full SIMD set") {
    const std::string src =
        "<?php\n"
        "extern \"C\" fn sph_alloc(sz: i64): *u8;\n"
        "extern \"C\" fn sph_free(p: *u8): void;\n"
        "fn sum_i64_buf(ptr: *i64, n: i64): i64 {\n"
        "    let mut total: i64 = 0;\n"
        "    let mut i: i64 = 0;\n"
        "    while (i < n) {\n"
        "        unsafe { total = total + *(ptr + i); }\n"
        "        i = i + 1;\n"
        "    }\n"
        "    return total;\n"
        "}\n"
        "fn main(): i32 {\n"
        "    unsafe {\n"
        "        let buf: *i64 = sph_alloc(40) as *i64;\n"
        "        *(buf + 0) = 10;\n"
        "        *(buf + 1) = 20;\n"
        "        *(buf + 2) = 30;\n"
        "        *(buf + 3) = 40;\n"
        "        *(buf + 4) = 50;\n"
        "        let s: i64 = sum_i64_buf(buf, 5);\n"
        "        sph_free(buf as *u8);\n"
        "        if (s == 150) { return 0; }\n"
        "    }\n"
        "    return 1;\n"
        "}\n";

    auto modO3 = compileProgramToOptimizedIR(src, OptimizationLevel::O3, false);
    CHECK(modO3 != nullptr);
    if (!modO3) return;

    std::ostringstream asmSs;
    X86_64CodeGen cg(asmSs);
    cg.setTarget(Target::getHostTarget());
    cg.setOptimizationLevel(OptimizationLevel::O3);
    cg.generate(*modO3);
    std::string asmText = asmSs.str();
    CHECK(asmText.find("paddq") != std::string::npos);

    std::ostringstream llvmSs;
    LLVMEmitter llvm(llvmSs);
    llvm.setTarget(Target::getHostTarget());
    llvm.emit(*modO3);
    std::string llvmText = llvmSs.str();
    CHECK(llvmText.find("@sph_simd_f32x4_splat") != std::string::npos);
    CHECK(llvmText.find("@sph_simd_f64x2_dot") != std::string::npos);
    CHECK(llvmText.find("@sph_simd_i64x2_add") != std::string::npos);
}

} // namespace sph
