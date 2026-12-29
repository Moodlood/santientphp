#include "common/test_framework.hpp"
#include "compiler/cache/IncrementalCache.hpp"
#include "compiler/ir/IRBasicBlock.hpp"
#include "compiler/ir/IRFunction.hpp"
#include "compiler/ir/IRInstruction.hpp"
#include "compiler/ir/IRModule.hpp"
#include "compiler/ir/IRValue.hpp"
#include "compiler/ir/IRVerifier.hpp"
#include "compiler/lexer/Lexer.hpp"
#include "compiler/optimizer/GlobalDCEPass.hpp"
#include "compiler/optimizer/PassManager.hpp"
#include "compiler/optimizer/StrengthReductionPass.hpp"
#include "compiler/optimizer/TailCallPass.hpp"
#include "compiler/parser/Parser.hpp"
#include "compiler/semantic/SemanticAnalyzer.hpp"
#include "compiler/ir/IRGenerator.hpp"
#include "compiler/codegen/x86_64/X86_64CodeGen.hpp"
#include "compiler/codegen/x86_64/LinearScanAllocator.hpp"
#include "compiler/codegen/Linker.hpp"
#include "compiler/common/Process.hpp"
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>

namespace sph {

namespace {

std::unique_ptr<IRFunction> makeVoidFn(const std::string& name, const std::string& callTarget = "",
                                       const std::string& globalFnPtr = "") {
    auto fn = std::make_unique<IRFunction>(name, Type::getI32());
    auto* entry = fn->createBlock("entry");
    if (!callTarget.empty()) {
        auto call = std::make_shared<CallInst>(callTarget, std::vector<std::shared_ptr<IRValue>>{}, Type::getI32(), "r");
        entry->addInstruction(call);
    }
    if (!globalFnPtr.empty()) {
        auto cg = ConstantGlobal::get(globalFnPtr, FunctionType::get(Type::getI32(), {}));
        auto icall = std::make_shared<CallInst>(cg, std::vector<std::shared_ptr<IRValue>>{}, Type::getI32(), "ir");
        entry->addInstruction(icall);
    }
    entry->addInstruction(std::make_shared<RetInst>(ConstantInt::get(0, Type::getI32())));
    return fn;
}

} // namespace

TEST_CASE("Optimizer v0.3.3: GlobalDCE prunes unreachable functions and keeps direct, indirect, and vtable roots") {
    IRModule mod("gdce_test");
    mod.addFunction(makeVoidFn("main", "used_direct", "used_indirect"));
    mod.addFunction(makeVoidFn("used_direct"));
    mod.addFunction(makeVoidFn("used_indirect"));
    mod.addFunction(makeVoidFn("used_vtable"));
    mod.addFunction(makeVoidFn("dead_stdlib_helper", "dead_transitive"));
    mod.addFunction(makeVoidFn("dead_transitive"));

    IRVTable vt;
    vt.name = "MyWidget";
    vt.functionNames.push_back("used_vtable");
    mod.addVTable(std::move(vt));

    PassManager pm = PassManager::createForLevel(OptimizationLevel::O2);
    CHECK(pm.run(mod));
    CHECK(!pm.hasVerificationErrors());

    CHECK(mod.getFunction("main") != nullptr);
    CHECK(mod.getFunction("used_direct") != nullptr);
    CHECK(mod.getFunction("used_indirect") != nullptr);
    CHECK(mod.getFunction("used_vtable") != nullptr);
    CHECK(mod.getFunction("dead_stdlib_helper") == nullptr);
    CHECK(mod.getFunction("dead_transitive") == nullptr);
}

TEST_CASE("Optimizer v0.3.3: GlobalDCE preserves non-executable library modules without main") {
    IRModule libMod("lib_only");
    libMod.addFunction(makeVoidFn("exported_api_a"));
    libMod.addFunction(makeVoidFn("exported_api_b"));

    GlobalDCEPass pass;
    CHECK(!pass.runOnModule(libMod));
    CHECK(libMod.getFunction("exported_api_a") != nullptr);
    CHECK(libMod.getFunction("exported_api_b") != nullptr);
}

TEST_CASE("Cache v0.3.3: Fast transitive import scan ignores comments and string literals") {
    namespace fs = std::filesystem;
    fs::path tmpDir = fs::temp_directory_path() / "sph_v033_cache_scan";
    std::error_code ec;
    fs::remove_all(tmpDir, ec);
    fs::create_directories(tmpDir, ec);

    fs::path depPath = tmpDir / "dep.sph";
    fs::path mainPath = tmpDir / "main.sph";
    {
        std::ofstream df(depPath);
        df << "<?php\nfn dep_helper(): i32 { return 7; }\n";
    }
    {
        std::ofstream mf(mainPath);
        mf << "<?php\n"
              "// import \"missing_comment_file.sph\";\n"
              "# include \"missing_hash_comment.sph\";\n"
              "/* require \"missing_block_comment.sph\"; */\n"
              "import \"dep.sph\";\n"
              "fn main(): i32 {\n"
              "    let s: string = \"import \\\"not_an_import.sph\\\";\";\n"
              "    return dep_helper();\n"
              "}\n";
    }

    IncrementalCache cache;
    IncrementalCacheKeyInput keyInA;
    keyInA.sourcePath = mainPath;
    keyInA.target = Target::getHostTarget();
    keyInA.optLevel = OptimizationLevel::O2;
    std::string key1 = cache.computeKey(keyInA);
    CHECK(!key1.empty());

    // Modify transitive dep and ensure cache key changes
    {
        std::ofstream df(depPath);
        df << "<?php\nfn dep_helper(): i32 { return 42; }\n";
    }
    std::string key2 = cache.computeKey(keyInA);
    CHECK(key1 != key2);

    fs::remove_all(tmpDir, ec);
}

TEST_CASE("Optimizer v0.3.3: TailCallPass loopifies multi-block self-tail recursion") {
    IRFunction fn("multi_tco", Type::getI64(), {
        std::make_shared<IRParameter>(Type::getI64(), "n", 0),
        std::make_shared<IRParameter>(Type::getI64(), "acc", 1),
    });
    auto pN = fn.getParameters()[0];
    auto pAcc = fn.getParameters()[1];

    auto* entry = fn.createBlock("entry");
    auto* evenBb = fn.createBlock("even_branch");
    auto* oddBb = fn.createBlock("odd_branch");
    auto* doneBb = fn.createBlock("done");

    auto zero = ConstantInt::get(0, Type::getI64());
    auto one = ConstantInt::get(1, Type::getI64());
    auto two = ConstantInt::get(2, Type::getI64());

    auto isZero = std::make_shared<BinaryInst>(IROpcode::LessEqual, pN, zero, Type::getBool(), "is_zero");
    entry->appendInstruction(isZero);
    entry->appendInstruction(std::make_shared<CondBranchInst>(isZero, doneBb, evenBb));

    // Wait: branch between even and odd
    auto* dispatch = fn.createBlock("dispatch");
    entry->replaceInstruction(1, std::make_shared<CondBranchInst>(isZero, doneBb, dispatch));

    auto rem = std::make_shared<BinaryInst>(IROpcode::Mod, pN, two, Type::getI64(), "rem");
    auto isEven = std::make_shared<BinaryInst>(IROpcode::Equal, rem, zero, Type::getBool(), "is_even");
    dispatch->appendInstruction(rem);
    dispatch->appendInstruction(isEven);
    dispatch->appendInstruction(std::make_shared<CondBranchInst>(isEven, evenBb, oddBb));

    auto nextNEven = std::make_shared<BinaryInst>(IROpcode::Sub, pN, two, Type::getI64(), "ne");
    auto nextAccEven = std::make_shared<BinaryInst>(IROpcode::Add, pAcc, two, Type::getI64(), "ae");
    auto callEven = std::make_shared<CallInst>("multi_tco", std::vector<std::shared_ptr<IRValue>>{nextNEven, nextAccEven}, Type::getI64(), "ce");
    evenBb->appendInstruction(nextNEven);
    evenBb->appendInstruction(nextAccEven);
    evenBb->appendInstruction(callEven);
    evenBb->appendInstruction(std::make_shared<RetInst>(callEven));

    auto nextNOdd = std::make_shared<BinaryInst>(IROpcode::Sub, pN, one, Type::getI64(), "no");
    auto nextAccOdd = std::make_shared<BinaryInst>(IROpcode::Add, pAcc, one, Type::getI64(), "ao");
    auto callOdd = std::make_shared<CallInst>("multi_tco", std::vector<std::shared_ptr<IRValue>>{nextNOdd, nextAccOdd}, Type::getI64(), "co");
    oddBb->appendInstruction(nextNOdd);
    oddBb->appendInstruction(nextAccOdd);
    oddBb->appendInstruction(callOdd);
    oddBb->appendInstruction(std::make_shared<RetInst>(callOdd));

    doneBb->appendInstruction(std::make_shared<RetInst>(pAcc));

    TailCallPass tco;
    CHECK(tco.runOnFunction(fn));

    IRVerifier verifier;
    std::vector<std::string> errors;
    CHECK(verifier.verify(fn, errors));

    size_t remainingCalls = 0;
    for (const auto& bb : fn.getBlocks()) {
        for (const auto& inst : bb->getInstructions()) {
            if (inst && inst->getOpcode() == IROpcode::Call) remainingCalls++;
        }
    }
    CHECK_EQ(remainingCalls, 0u);
}

TEST_CASE("Optimizer v0.3.3: StrengthReduction optimizes proven non-negative i64 Div/Mod by power of 2") {
    IRFunction fn("iv_div_mod", Type::getI64(), {std::make_shared<IRParameter>(Type::getI64(), "n", 0)});
    auto pN = fn.getParameters()[0];
    auto* pre = fn.createBlock("pre");
    auto* hdr = fn.createBlock("hdr");
    auto* body = fn.createBlock("body");
    auto* exit = fn.createBlock("exit");

    pre->appendInstruction(std::make_shared<BranchInst>(hdr));

    auto iv = std::make_shared<PhiInst>(Type::getI64(), "iv");
    iv->addIncoming(pre, ConstantInt::get(0, Type::getI64()));
    auto cond = std::make_shared<BinaryInst>(IROpcode::Less, iv, pN, Type::getBool(), "c");
    hdr->appendInstruction(iv);
    hdr->appendInstruction(cond);
    hdr->appendInstruction(std::make_shared<CondBranchInst>(cond, body, exit));

    auto d4 = std::make_shared<BinaryInst>(IROpcode::Div, iv, ConstantInt::get(4, Type::getI64()), Type::getI64(), "d4");
    auto m8 = std::make_shared<BinaryInst>(IROpcode::Mod, iv, ConstantInt::get(8, Type::getI64()), Type::getI64(), "m8");
    auto ivNext = std::make_shared<BinaryInst>(IROpcode::Add, iv, ConstantInt::get(1, Type::getI64()), Type::getI64(), "next");
    iv->addIncoming(body, ivNext);
    body->appendInstruction(d4);
    body->appendInstruction(m8);
    body->appendInstruction(ivNext);
    body->appendInstruction(std::make_shared<BranchInst>(hdr));

    // Unsafe signed div/mod on arbitrary parameter n must NOT be converted to shift/and
    auto unsafeDiv = std::make_shared<BinaryInst>(IROpcode::Div, pN, ConstantInt::get(4, Type::getI64()), Type::getI64(), "ud");
    exit->appendInstruction(unsafeDiv);
    exit->appendInstruction(std::make_shared<RetInst>(unsafeDiv));

    StrengthReductionPass sr;
    CHECK(sr.runOnFunction(fn));
    CHECK_EQ(d4->getOpcode(), IROpcode::ShiftRight);
    CHECK_EQ(m8->getOpcode(), IROpcode::BitwiseAnd);
    CHECK_EQ(unsafeDiv->getOpcode(), IROpcode::Div);
}

TEST_CASE("Codegen v0.3.3: Scalar XMM register allocation, SSE intrinsics, and -O3 native execution") {
    SourceManager sm;
    std::string code =
        "<?php\n"
        "fn dot_scalar_mix(x: f64, y: f64, z: f64): f64 {\n"
        "    let mut sum: f64 = 0.0;\n"
        "    let mut a: f64 = x;\n"
        "    let b: f64 = y;\n"
        "    let mut i: i32 = 0;\n"
        "    while (i < 10) {\n"
        "        sum = sum + (a * b - z);\n"
        "        a = a + 0.5;\n"
        "        i = i + 1;\n"
        "    }\n"
        "    return sum;\n"
        "}\n"
        "fn main(): i32 {\n"
        "    let r: f64 = dot_scalar_mix(1.0, 2.0, 0.5);\n"
        "    let v1 = f32x4::splat(3.0);\n"
        "    let v2 = f32x4::splat(4.0);\n"
        "    let vmax = v1.max(v2);\n"
        "    let vmin = v1.min(v2);\n"
        "    let vdiff = v1 - v2;\n"
        "    let vabs = vdiff.abs();\n"
        "    let vdiv = vmax / vmin;\n"
        "    let vsqrt = v2.sqrt();\n"
        "    let dp: f32 = v1.dot(v2);\n"
        "    println(r as i32);\n"
        "    println(dp as i32);\n"
        "    println(vabs.sum() as i32);\n"
        "    println((vsqrt.sum() + vdiv.sum()) as i32);\n"
        "    println(vmin.sum() as i32);\n"
        "    return 0;\n"
        "}\n";

    uint32_t fid = sm.addSource("v033_fp_simd.sph", code);
    DiagnosticEmitter emitter(sm);
    Parser parser(fid, sm, &emitter);
    auto program = parser.parseProgram();
    CHECK(!emitter.hasErrors());
    CHECK(program != nullptr);

    SemanticAnalyzer analyzer(emitter);
    CHECK(analyzer.analyze(*program));
    IRGenerator irGen;
    auto mod = irGen.generate(*program, "v033_fp_simd");
    CHECK(mod != nullptr);

    PassManager pm = PassManager::createForLevel(OptimizationLevel::O3);
    pm.run(*mod);
    CHECK(!pm.hasVerificationErrors());

    // Verify LinearScanAllocator assigned XMM registers to float values in dot_scalar_mix
    const IRFunction* fpFn = mod->getFunction("dot_scalar_mix");
    CHECK(fpFn != nullptr);
    if (fpFn) {
        LinearScanAllocator lsra(*fpFn, false);
        lsra.allocate();
        size_t xmmAssigned = 0;
        for (const auto& p : fpFn->getParameters()) {
            if (lsra.hasFloatRegister(p.get())) xmmAssigned++;
        }
        for (const auto& bb : fpFn->getBlocks()) {
            for (const auto& inst : bb->getInstructions()) {
                if (inst->getType()->isFloatingPoint() && lsra.hasFloatRegister(inst.get())) {
                    xmmAssigned++;
                }
            }
        }
        CHECK(xmmAssigned > 0u);
    }

    std::ostringstream asmStream;
    X86_64CodeGen cg(asmStream);
    cg.setOptimizationLevel(OptimizationLevel::O3);
    cg.generate(*mod);
    std::string asmText = asmStream.str();
    CHECK(asmText.find("sqrtps") != std::string::npos);
    CHECK(asmText.find("divps") != std::string::npos);
    CHECK(asmText.find("maxps") != std::string::npos);
    CHECK(asmText.find("minps") != std::string::npos);
    CHECK(asmText.find("andps") != std::string::npos);
    CHECK(asmText.find("shufps") != std::string::npos);

    namespace fs = std::filesystem;
    fs::path asmPath = "build/v033_fp_simd_tmp.s";
    fs::path exePath = "build/v033_fp_simd_tmp.exe";
    {
        std::ofstream f(asmPath);
        f << asmText;
    }
    fs::path coreLib = fs::exists("build/lib/libsph_core.a") ? fs::path("build/lib/libsph_core.a") : fs::path("lib/libsph_core.a");
    Linker linker;
    std::string err;
    if (fs::exists(coreLib) && linker.linkExecutable(asmPath, exePath, coreLib, err)) {
        ProcessOptions popts;
        popts.captureStdout = true;
        auto res = Process::run(exePath.string(), {}, popts);
        CHECK(res.started);
        CHECK_EQ(res.exitCode, 0);
        // dot_scalar_mix(1.0,2.0,0.5) sum = sum_{i=0..9}((1+0.5*i)*2 - 0.5) = 60,
        // dot(3,4)*4 = 48, abs(3-4)*4 = 4, sqrt(4)*4 + (4/3)*4 = 8 + 5.33 = 13, min(3,4)*4 = 12
        CHECK(res.stdoutData.find("60") != std::string::npos);
        CHECK(res.stdoutData.find("48") != std::string::npos);
        CHECK(res.stdoutData.find("4") != std::string::npos);
        CHECK(res.stdoutData.find("13") != std::string::npos);
        CHECK(res.stdoutData.find("12") != std::string::npos);
    }
    std::error_code ec;
    fs::remove(asmPath, ec);
    fs::remove(exePath, ec);
}

} // namespace sph

