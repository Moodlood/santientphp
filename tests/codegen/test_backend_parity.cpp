#include "common/test_framework.hpp"
#include "compiler/codegen/Linker.hpp"
#include "compiler/codegen/llvm/LLVMEmitter.hpp"
#include "compiler/codegen/x86_64/X86_64CodeGen.hpp"
#include "compiler/diagnostics/DiagnosticEmitter.hpp"
#include "compiler/ir/IRGenerator.hpp"
#include "compiler/optimizer/PassManager.hpp"
#include "compiler/parser/Parser.hpp"
#include "compiler/source/SourceManager.hpp"
#include "compiler/semantic/SemanticAnalyzer.hpp"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace sph {

namespace {

bool compileAndRunNative(const IRModule& module, OptimizationLevel optLevel, const std::string& tag, std::vector<std::string>& outLines) {
    std::filesystem::path tempAsm = "test_parity_" + tag + ".s";
    std::filesystem::path tempExe = "test_parity_" + tag + ".exe";
    std::filesystem::path runtimeLib = "build_rel/lib/libsph_runtime.a";
    if (!std::filesystem::exists(runtimeLib)) {
        if (std::filesystem::exists("build_dbg/lib/libsph_runtime.a")) {
            runtimeLib = "build_dbg/lib/libsph_runtime.a";
        } else if (std::filesystem::exists("build/lib/libsph_runtime.a")) {
            runtimeLib = "build/lib/libsph_runtime.a";
        } else if (std::filesystem::exists("lib/libsph_runtime.a")) {
            runtimeLib = "lib/libsph_runtime.a";
        }
    }

    {
        std::ofstream asmFile(tempAsm);
        X86_64CodeGen codegen(asmFile);
        codegen.setOptimizationLevel(optLevel);
        codegen.generate(module);
    }

    Linker linker;
    std::string errorMsg;
    bool linkOk = linker.linkExecutable(tempAsm, tempExe, runtimeLib, errorMsg);
    std::error_code ec;
    std::filesystem::remove(tempAsm, ec);

    if (!linkOk || !std::filesystem::exists(tempExe)) {
        return false;
    }

    std::string outputLog = "test_parity_" + tag + "_out.txt";
    std::string runCmd = std::string(SPH_RUN_PREFIX) + tempExe.string() + " > " + outputLog;
    int runRes = std::system(runCmd.c_str());

    std::ifstream outFile(outputLog);
    std::string line;
    outLines.clear();
    while (std::getline(outFile, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        outLines.push_back(line);
    }
    outFile.close();

    std::filesystem::remove(tempExe, ec);
    std::filesystem::remove(outputLog, ec);

    return runRes == 0;
}

std::string emitLLVMIR(const IRModule& module) {
    std::ostringstream ss;
    LLVMEmitter emitter(ss);
    emitter.emit(module);
    return ss.str();
}

bool verifyBackendParity(const std::string& code, const std::vector<std::string>& expectedOutput, const std::string& testName) {
    SourceManager sm;
    uint32_t fileId = sm.addSource("parity_" + testName + ".sph", code);
    DiagnosticEmitter emitter(sm);
    Parser parser(fileId, sm, &emitter);
    auto program = parser.parseProgram();
    if (!program) return false;

    SemanticAnalyzer analyzer(emitter);
    if (!analyzer.analyze(*program)) return false;

    // Test across all optimization levels: -O0, -O1, -O2, -O3
    OptimizationLevel optLevels[] = {
        OptimizationLevel::O0,
        OptimizationLevel::O1,
        OptimizationLevel::O2,
        OptimizationLevel::O3
    };

    std::vector<std::string> baselineLines;

    for (int i = 0; i < 4; ++i) {
        OptimizationLevel lvl = optLevels[i];
        std::string tag = testName + "_O" + std::to_string(i);

        IRGenerator irGen;
        auto irMod = irGen.generate(*program, "mod_" + tag);
        if (!irMod) return false;

        auto pm = PassManager::createForLevel(lvl);
        pm.setVerifyEachPass(true);
        pm.run(*irMod);

        // Native backend execution
        std::vector<std::string> nativeLines;
        if (!compileAndRunNative(*irMod, lvl, tag, nativeLines)) {
            return false;
        }

        if (nativeLines.size() != expectedOutput.size()) return false;
        for (size_t k = 0; k < expectedOutput.size(); ++k) {
            if (nativeLines[k] != expectedOutput[k]) return false;
        }

        // Verify LLVM IR backend emission
        std::string llvmIR = emitLLVMIR(*irMod);
        if (llvmIR.empty()) return false;
        if (llvmIR.find("target triple") == std::string::npos) return false;
        if (llvmIR.find("define") == std::string::npos) return false;

        // If clang is available on host PATH, also compile & execute LLVM IR and assert exact stdout parity
        static int hasClangTool = []() -> int {
            return (std::system("clang --version >nul 2>&1") == 0 ||
                    std::system("clang --version >/dev/null 2>&1") == 0) ? 1 : 0;
        }();
        if (hasClangTool) {
            std::filesystem::path tempLl = "test_parity_" + tag + "_llvm.ll";
            std::filesystem::path tempLlObj = "test_parity_" + tag + "_llvm.o";
            std::filesystem::path tempLlExe = "test_parity_" + tag + "_llvm.exe";
            std::filesystem::path runtimeLib = "build_rel/lib/libsph_runtime.a";
            if (!std::filesystem::exists(runtimeLib)) {
                if (std::filesystem::exists("build_dbg/lib/libsph_runtime.a")) {
                    runtimeLib = "build_dbg/lib/libsph_runtime.a";
                } else if (std::filesystem::exists("build/lib/libsph_runtime.a")) {
                    runtimeLib = "build/lib/libsph_runtime.a";
                } else if (std::filesystem::exists("lib/libsph_runtime.a")) {
                    runtimeLib = "lib/libsph_runtime.a";
                }
            }
            {
                std::ofstream llOut(tempLl);
                llOut << llvmIR;
            }
#if defined(_WIN32)
            std::string objCmd = "clang -c -x ir -Wno-override-module --target=x86_64-w64-windows-gnu -O0 " +
                tempLl.string() + " -o " + tempLlObj.string() + " 2>&1";
            int ccRes = std::system(objCmd.c_str());
            if (ccRes == 0 && std::filesystem::exists(tempLlObj)) {
                std::string linkCmd = "gcc " + tempLlObj.string() + " " + runtimeLib.string() +
                    " -lws2_32 -lwinhttp -lole32 -lcomctl32 -lgdi32 -luser32 -lopengl32 -lwinmm -ldbghelp"
#ifdef SPH_SANITIZE_LINK_FLAGS
                    " " + std::string(SPH_SANITIZE_LINK_FLAGS) +
#endif
                    " -o " + tempLlExe.string() + " 2>&1";
                ccRes = std::system(linkCmd.c_str());
            }
#elif defined(SPH_COVERAGE_ENABLED)
            std::string objCmd = "clang -c -x ir -Wno-override-module -O0 " +
                tempLl.string() + " -o " + tempLlObj.string() + " 2>&1";
            int ccRes = std::system(objCmd.c_str());
            if (ccRes == 0 && std::filesystem::exists(tempLlObj)) {
                std::string linkCmd = "gcc " + tempLlObj.string() + " " + runtimeLib.string() +
                    " --coverage -lm -lpthread -ldl -o " + tempLlExe.string() + " 2>&1";
                ccRes = std::system(linkCmd.c_str());
            }
#else
            std::string compileCmd = "clang -Wno-override-module -O0 " + tempLl.string() + " " + runtimeLib.string() +
                " -lm -lpthread -ldl"
#ifdef SPH_SANITIZE_LINK_FLAGS
                " " + std::string(SPH_SANITIZE_LINK_FLAGS) +
#endif
                " -o " + tempLlExe.string() + " 2>&1";
            int ccRes = std::system(compileCmd.c_str());
#endif
            std::error_code ecLl;
            std::filesystem::remove(tempLl, ecLl);
            std::filesystem::remove(tempLlObj, ecLl);
            if (ccRes != 0 || !std::filesystem::exists(tempLlExe)) {
                return false;
            }
            std::string llvmOutLog = "test_parity_" + tag + "_llvm_out.txt";
            std::string llvmRunCmd = std::string(SPH_RUN_PREFIX) + tempLlExe.string() + " > " + llvmOutLog;
            int llvmRunRes = std::system(llvmRunCmd.c_str());
            std::vector<std::string> llvmLines;
            {
                std::ifstream lf(llvmOutLog);
                std::string l;
                while (std::getline(lf, l)) {
                    if (!l.empty() && l.back() == '\r') l.pop_back();
                    llvmLines.push_back(l);
                }
            }
            std::filesystem::remove(tempLlExe, ecLl);
            std::filesystem::remove(llvmOutLog, ecLl);
            if (llvmRunRes != 0 || llvmLines != expectedOutput) {
                return false;
            }
        }

        // Optimization consistency check: outputs across -O0..-O3 must be identical
        if (i == 0) {
            baselineLines = nativeLines;
        } else {
            if (nativeLines != baselineLines) return false;
        }
    }

    return true;
}

} // namespace

TEST_CASE("Backend Parity: Integer and Bitwise Operations across -O0 to -O3") {
    std::string code =
        "<?php\n"
        "fn main(): i32 {\n"
        "    let a: i32 = 120;\n"
        "    let b: i32 = 15;\n"
        "    println(a + b);\n"
        "    println(a - b);\n"
        "    println(a * b);\n"
        "    println(a / b);\n"
        "    println(a % b);\n"
        "    println(a & b);\n"
        "    println(a | b);\n"
        "    println(a ^ b);\n"
        "    println(b << 2);\n"
        "    println(a >> 2);\n"
        "    return 0;\n"
        "}\n";

    std::vector<std::string> expected = {
        "135", "105", "1800", "8", "0",
        "8", "127", "119", "60", "30"
    };

    CHECK(verifyBackendParity(code, expected, "int_bitwise"));
}

TEST_CASE("Backend Parity: Floating-Point Arithmetic and Comparisons across -O0 to -O3") {
    std::string code =
        "<?php\n"
        "fn main(): i32 {\n"
        "    let x: f64 = 10.5;\n"
        "    let y: f64 = 2.5;\n"
        "    println(x + y);\n"
        "    println(x - y);\n"
        "    println(x * y);\n"
        "    println(x / y);\n"
        "    if (x > y) { println(1); } else { println(0); }\n"
        "    if (x <= y) { println(1); } else { println(0); }\n"
        "    return 0;\n"
        "}\n";

    std::vector<std::string> expected = {
        "13", "8", "26.25", "4.2", "1", "0"
    };

    CHECK(verifyBackendParity(code, expected, "fp_ops"));
}

TEST_CASE("Backend Parity: Control Flow, Loops, and Break/Continue across -O0 to -O3") {
    std::string code =
        "<?php\n"
        "fn main(): i32 {\n"
        "    let mut sum: i32 = 0;\n"
        "    let mut i: i32 = 0;\n"
        "    while (i < 10) {\n"
        "        i = i + 1;\n"
        "        if (i == 3) { continue; }\n"
        "        if (i == 8) { break; }\n"
        "        sum = sum + i;\n"
        "    }\n"
        "    println(sum);\n" // 1 + 2 + 4 + 5 + 6 + 7 = 25
        "    println(i);\n"   // 8
        "    return 0;\n"
        "}\n";

    CHECK(verifyBackendParity(code, {"25", "8"}, "loop_ctrl"));
}

TEST_CASE("Backend Parity: Struct Construction, Mutation, and Field Reads across -O0 to -O3") {
    std::string code =
        "<?php\n"
        "struct Point {\n"
        "    x: i32,\n"
        "    y: i32,\n"
        "}\n"
        "fn manhattan(p: Point): i32 {\n"
        "    return p.x + p.y;\n"
        "}\n"
        "fn main(): i32 {\n"
        "    let mut pt = Point { x: 14, y: 28 };\n"
        "    println(manhattan(pt));\n"
        "    pt.x = 100;\n"
        "    println(manhattan(pt));\n"
        "    return 0;\n"
        "}\n";

    CHECK(verifyBackendParity(code, {"42", "128"}, "struct_ops"));
}

TEST_CASE("Backend Parity: Recursion and Nested Functions across -O0 to -O3") {
    std::string code =
        "<?php\n"
        "fn fib(n: i32): i32 {\n"
        "    if (n <= 1) { return n; }\n"
        "    return fib(n - 1) + fib(n - 2);\n"
        "}\n"
        "fn fact(n: i32): i32 {\n"
        "    if (n <= 1) { return 1; }\n"
        "    return n * fact(n - 1);\n"
        "}\n"
        "fn main(): i32 {\n"
        "    println(fib(7));\n"  // 13
        "    println(fact(5));\n" // 120
        "    return 0;\n"
        "}\n";

    CHECK(verifyBackendParity(code, {"13", "120"}, "recursion_parity"));
}

TEST_CASE("Backend Parity: Heap Box Allocations and Determinisitic Deallocations across -O0 to -O3") {
    std::string code =
        "<?php\n"
        "struct BoxItem {\n"
        "    val: i32,\n"
        "}\n"
        "fn compute(): i32 {\n"
        "    let b = Box::new(BoxItem { val: 777 });\n"
        "    return b.val;\n"
        "}\n"
        "fn main(): i32 {\n"
        "    let val = compute();\n"
        "    println(val);\n"
        "    return 0;\n"
        "}\n";

    CHECK(verifyBackendParity(code, {"777"}, "box_heap_parity"));
}

TEST_CASE("Backend Parity: Loop-Scoped Box Allocations Stack Reuse across -O0 to -O3") {
    std::string code =
        "<?php\n"
        "struct Node {\n"
        "    value: i32,\n"
        "}\n"
        "fn main(): i32 {\n"
        "    mut i: i32 = 0;\n"
        "    mut sum: i32 = 0;\n"
        "    while (i < 100) {\n"
        "        let b: Box<Node> = Box::new(Node { value: i });\n"
        "        if (i % 2 == 0) {\n"
        "            sum = sum + b.value;\n"
        "        }\n"
        "        i = i + 1;\n"
        "    }\n"
        "    println(sum);\n"
        "    return 0;\n"
        "}\n";

    CHECK(verifyBackendParity(code, {"2450"}, "loop_box_stack_reuse"));
}

TEST_CASE("Backend Parity: Nested Loop LSR, Factoring, and 4x Unrolling across -O0 to -O3") {
    std::string code =
        "<?php\n"
        "fn sum_grid(n: i32): i32 {\n"
        "    mut total: i32 = 0;\n"
        "    mut i: i32 = 0;\n"
        "    while (i < n) {\n"
        "        mut j: i32 = 0;\n"
        "        while (j < n) {\n"
        "            mut k: i32 = 0;\n"
        "            while (k < n) {\n"
        "                total = total + (i * k + k * j);\n"
        "                k = k + 1;\n"
        "            }\n"
        "            j = j + 1;\n"
        "        }\n"
        "        i = i + 1;\n"
        "    }\n"
        "    return total;\n"
        "}\n"
        "fn main(): i32 {\n"
        "    println(sum_grid(0));\n"
        "    println(sum_grid(3));\n"
        "    println(sum_grid(11));\n"
        "    return 0;\n"
        "}\n";

    // n=3: 3*3*(0+1+2)*... -> sum_{i,j,k=0..n-1} (i+j)*k = n^2 * (n-1) * (n*(n-1)/2)
    // n=3: 9 * 2 * 3 = 54; n=11: 121 * 10 * 55 = 66550
    CHECK(verifyBackendParity(code, {"0", "54", "66550"}, "lsr_unroll_parity"));
}

TEST_CASE("Backend Parity: String Concatenation MRU Fast Path across -O0 to -O3") {
    std::string code =
        "<?php\n"
        "fn main(): i32 {\n"
        "    mut s: string = \"start\";\n"
        "    mut i: i32 = 0;\n"
        "    while (i < 120) {\n"
        "        s = s . \"a\";\n"
        "        i = i + 1;\n"
        "    }\n"
        "    println(strlen(s));\n"
        "    return 0;\n"
        "}\n";

    CHECK(verifyBackendParity(code, {"125"}, "string_mru_parity"));
}

TEST_CASE("Backend Parity: Atomic Arc<T> Retain, Clone, Count, and Release across -O0 to -O3") {
    std::string code =
        "<?php\n"
        "struct Payload {\n"
        "    val: i32,\n"
        "}\n"
        "fn inspect_arc(p: Arc<Payload>): i32 {\n"
        "    println(Arc::count(p));\n"
        "    return p.val;\n"
        "}\n"
        "fn main(): i32 {\n"
        "    let a = Arc::new(Payload { val: 99 });\n"
        "    println(Arc::count(a));\n"
        "    let b = a;\n"
        "    println(Arc::count(a));\n"
        "    let c = Arc::clone(a);\n"
        "    println(Arc::count(a));\n"
        "    println(inspect_arc(b));\n"
        "    println(Arc::count(a));\n"
        "    return 0;\n"
        "}\n";

    // a(1) -> b=a(2) -> c=clone(a)(3) -> inspect_arc(b) retains param on entry(4) & releases on exit(3)
    CHECK(verifyBackendParity(code, {"1", "2", "3", "4", "99", "3"}, "arc_parity"));
}

TEST_CASE("Backend Parity: Byte-Accurate *u8/*u16/*u32 Loads and Stores across -O0 to -O3") {
    std::string code =
        "<?php\n"
        "extern fn sph_alloc(size: i64): *u8;\n"
        "extern fn sph_free(ptr: *u8): void;\n"
        "fn main(): i32 {\n"
        "    unsafe {\n"
        "        let raw = sph_alloc(16 as i64);\n"
        "        let p32 = raw as *u32;\n"
        "        *p32 = 0x11223344 as u32;\n"
        "        let p8 = raw as *u8;\n"
        "        let p8_1 = ((raw as usize) + 1) as *u8;\n"
        "        let p8_2 = ((raw as usize) + 2) as *u8;\n"
        "        let p8_3 = ((raw as usize) + 3) as *u8;\n"
        "        *p8_1 = 0xAA as u8;\n"
        "        println((*p8) as i32);\n"
        "        println((*p8_1) as i32);\n"
        "        println((*p8_2) as i32);\n"
        "        println((*p8_3) as i32);\n"
        "        let p16 = ((raw as usize) + 4) as *u16;\n"
        "        let p16_next = ((raw as usize) + 6) as *u16;\n"
        "        *p16_next = 0xBEEF as u16;\n"
        "        *p16 = 0xCAFE as u16;\n"
        "        println((*p16) as i32);\n"
        "        println((*p16_next) as i32);\n"
        "        sph_free(raw);\n"
        "    }\n"
        "    return 0;\n"
        "}\n";

    // 0x44=68, 0xAA=170, 0x22=34, 0x11=17, 0xCAFE=51966, 0xBEEF=48879
    CHECK(verifyBackendParity(code, {"68", "170", "34", "17", "51966", "48879"}, "subword_ptr_parity"));
}

TEST_CASE("Backend Parity: Nested 4th+ Arg Call and Fat Interface + Float Multi-Arg ABI across -O0 to -O3") {
    std::string code =
        "<?php\n"
        "interface Metric {\n"
        "    fn score(): i32;\n"
        "}\n"
        "class BoxedMetric implements Metric {\n"
        "    base: i32,\n"
        "    fn score(): i32 { return this.base * 3; }\n"
        "}\n"
        "fn make_fourth(a: i32, b: i32): i32 { return a * 10 + b; }\n"
        "fn combine4(a: i32, b: i32, c: i32, d: i32): i32 {\n"
        "    return a + b * 2 + c * 3 + d * 4;\n"
        "}\n"
        "fn eval_iface(m: Metric, x: f32, y: f32, scale: f64, bonus: i32): i32 {\n"
        "    let sx = (x + y) as i32;\n"
        "    let sc = scale as i32;\n"
        "    return m.score() + sx + sc + bonus;\n"
        "}\n"
        "fn main(): i32 {\n"
        "    println(combine4(1, 2, 3, make_fourth(4, 5)));\n"
        "    let bm = BoxedMetric { base: 7 };\n"
        "    println(eval_iface(bm, 2.5 as f32, 3.5 as f32, 4.0, 10));\n"
        "    return 0;\n"
        "}\n";

    // combine4(1, 2, 3, 45) = 1 + 4 + 9 + 180 = 194
    // eval_iface(bm(21), 2.5, 3.5, 4.0, 10) = 21 + 6 + 4 + 10 = 41
    CHECK(verifyBackendParity(code, {"194", "41"}, "multi_arg_iface_abi_parity"));
}

TEST_CASE("Backend Parity: Non-8-Byte Struct Field Assignment & Nested Deref Member Access across -O0 to -O3") {
    std::string code =
        "<?php\n"
        "extern fn sph_alloc(size: i64): *u8;\n"
        "extern fn sph_free(ptr: *u8): void;\n"
        "struct AnimState {\n"
        "    frame: i32,\n"
        "    timer: i32,\n"
        "    active: u8,\n"
        "}\n"
        "struct Player {\n"
        "    health: i32,\n"
        "    anim: AnimState,\n"
        "    armor: i32,\n"
        "}\n"
        "fn make_anim(f: i32, t: i32, a: u8): AnimState {\n"
        "    return AnimState { frame: f, timer: t, active: a };\n"
        "}\n"
        "fn bump_anim(a: *AnimState): void {\n"
        "    unsafe {\n"
        "        (*a).frame = (*a).frame + 5;\n"
        "    }\n"
        "}\n"
        "fn main(): i32 {\n"
        "    unsafe {\n"
        "        let raw = sph_alloc(sizeof(Player) as i64);\n"
        "        let p = raw as *Player;\n"
        "        (*p).health = 100;\n"
        "        (*p).armor = 50;\n"
        "        (*p).anim = make_anim(3, 9, 1 as u8);\n"
        "        bump_anim(&((*p).anim));\n"
        "        println((*p).health);\n"
        "        println((*p).anim.frame);\n"
        "        println((*p).anim.timer);\n"
        "        println((*p).anim.active as i32);\n"
        "        println((*p).armor);\n"
        "        sph_free(raw);\n"
        "    }\n"
        "    return 0;\n"
        "}\n";

    CHECK(verifyBackendParity(code, {"100", "8", "9", "1", "50"}, "struct_field_assign_nested_deref"));
}

TEST_CASE("Backend Parity: Loop-Carried Vars in Nested If/Else & Inline f32x4 across -O0 to -O3") {
    std::string code =
        "<?php\n"
        "fn sim_loop(): i32 {\n"
        "    mut running: bool = true;\n"
        "    mut tick: i32 = 0;\n"
        "    mut acc: i32 = 0;\n"
        "    while (running) {\n"
        "        tick = tick + 1;\n"
        "        if (tick < 5) {\n"
        "            if (tick % 2 == 0) {\n"
        "                acc = acc + 10;\n"
        "            } else {\n"
        "                acc = acc + 1;\n"
        "            }\n"
        "        } else {\n"
        "            if (tick == 6) {\n"
        "                running = false;\n"
        "            } else {\n"
        "                acc = acc + 100;\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "    return acc;\n"
        "}\n"
        "fn simd_temp(): i32 {\n"
        "    let a = f32x4(1.0 as f32, 2.0 as f32, 3.0 as f32, 4.0 as f32);\n"
        "    let b = f32x4(5.0 as f32, 6.0 as f32, 7.0 as f32, 8.0 as f32);\n"
        "    let c = (a + b) * f32x4(2.0 as f32, 2.0 as f32, 2.0 as f32, 2.0 as f32);\n"
        "    return (c.x + c.w) as i32;\n"
        "}\n"
        "fn main(): i32 {\n"
        "    println(sim_loop());\n"
        "    println(simd_temp());\n"
        "    return 0;\n"
        "}\n";

    // tick 1:+1, 2:+10, 3:+1, 4:+10, 5:+100, 6:stop => 122
    // simd: (1+5)*2 + (4+8)*2 = 12 + 24 = 36
    CHECK(verifyBackendParity(code, {"122", "36"}, "loop_ifelse_simd_parity"));
}

TEST_CASE("Backend Parity: Phase 2 Enums & Fixed-Size Arrays [T; N] in Value Structs across -O0 to -O3") {
    std::string code =
        "<?php\n"
        "struct SpConfig {\n"
        "    mode: RenderMode,\n"
        "    mat: [i32; 9],\n"
        "    tag: i32,\n"
        "}\n"
        "enum RenderMode {\n"
        "    Soft = 10,\n"
        "    Accel = 20,\n"
        "    Headless = 30,\n"
        "}\n"
        "fn build_cfg(m: RenderMode): SpConfig {\n"
        "    mut cfg = SpConfig { mode: m, mat: [1; 9], tag: 77 };\n"
        "    cfg.mat[0] = 5;\n"
        "    cfg.mat[4] = 9;\n"
        "    cfg.mat[8] = 13;\n"
        "    return cfg;\n"
        "}\n"
        "fn mode_code(m: RenderMode): i32 {\n"
        "    return match (m) {\n"
        "        RenderMode::Soft => 1,\n"
        "        RenderMode::Accel => 2,\n"
        "        RenderMode::Headless => 3,\n"
        "        _ => 0\n"
        "    };\n"
        "}\n"
        "fn main(): i32 {\n"
        "    let c1 = build_cfg(RenderMode::Accel);\n"
        "    mut c2 = c1;\n"
        "    c2.mat[4] = 100;\n"
        "    println(mode_code(c1.mode));\n"
        "    println(c1.mat[0] + c1.mat[4] + c1.mat[8] + c1.mat[1]);\n"
        "    println(c2.mat[4]);\n"
        "    println(c1.tag);\n"
        "    return 0;\n"
        "}\n";

    // mode_code(Accel)=2; c1: 5+9+13+1=28 (unaffected by c2 mutation!); c2.mat[4]=100; tag=77
    CHECK(verifyBackendParity(code, {"2", "28", "100", "77"}, "enum_array_struct_parity"));
}

TEST_CASE("Backend Parity: Phase 2 Value Result<LargeStruct, E> & Option<T> with ? and match across -O0 to -O3") {
    std::string code =
        "<?php\n"
        "struct LargePayload {\n"
        "    a: i64,\n"
        "    b: i64,\n"
        "    c: i64,\n"
        "    d: i64,\n"
        "    e: i32,\n"
        "}\n"
        "fn load_payload(ok: bool): Result<LargePayload, string> {\n"
        "    if (!ok) {\n"
        "        return Err(\"load_failed\");\n"
        "    }\n"
        "    return Ok(LargePayload { a: 10 as i64, b: 20 as i64, c: 30 as i64, d: 40 as i64, e: 5 });\n"
        "}\n"
        "fn transform_payload(ok: bool): Result<i64, string> {\n"
        "    let p = load_payload(ok)?;\n"
        "    return Ok(p.a + p.b + p.c + p.d + (p.e as i64));\n"
        "}\n"
        "fn chain_opt(v: i32): Option<i32> {\n"
        "    if (v < 0) { return None; }\n"
        "    return Some(v + 10);\n"
        "}\n"
        "fn double_opt(v: i32): Option<i32> {\n"
        "    let x = chain_opt(v)?;\n"
        "    return Some(x * 2);\n"
        "}\n"
        "fn main(): i32 {\n"
        "    let r_ok = transform_payload(true);\n"
        "    let r_err = transform_payload(false);\n"
        "    println(r_ok.unwrap());\n"
        "    println(r_err.unwrap_or(-1 as i64));\n"
        "    let msg = match (r_err) {\n"
        "        Ok(v) => \"ok\",\n"
        "        Err(e) => e\n"
        "    };\n"
        "    println(msg);\n"
        "    let o1 = double_opt(5);\n"
        "    let o2 = double_opt(-3);\n"
        "    println(match (o1) { Some(v) => v, None => -99 });\n"
        "    println(match (o2) { Some(v) => v, None => -99 });\n"
        "    return 0;\n"
        "}\n";

    // r_ok = 10+20+30+40+5 = 105; r_err.unwrap_or = -1; msg = load_failed; o1 = (5+10)*2 = 30; o2 = -99
    CHECK(verifyBackendParity(code, {"105", "-1", "load_failed", "30", "-99"}, "value_result_option_parity"));
}

TEST_CASE("Backend Parity: Phase 2 Generic Classes/Interfaces/Inference, Fn Pointers & Closures across -O0 to -O3") {
    std::string code =
        "<?php\n"
        "interface Producer<T> {\n"
        "    fn produce(): T;\n"
        "}\n"
        "class ConstProducer<T> implements Producer<T> {\n"
        "    item: T,\n"
        "    fn produce(): T { return this.item; }\n"
        "    fn combine_with<U>(other: U, pick_first: bool): i32 {\n"
        "        if (pick_first) { return 11; }\n"
        "        return 22;\n"
        "    }\n"
        "}\n"
        "struct CallbackHolder {\n"
        "    op: fn(i32, i32): i32,\n"
        "}\n"
        "fn inferred_add<T>(a: T, b: T): T {\n"
        "    return a + b;\n"
        "}\n"
        "fn read_producer(p: Producer<i32>): i32 {\n"
        "    return p.produce();\n"
        "}\n"
        "fn run_closure(f: Fn(i32): i32, x: i32): i32 {\n"
        "    return f(x);\n"
        "}\n"
        "fn plain_double(x: i32): i32 {\n"
        "    return x * 2;\n"
        "}\n"
        "fn main(): i32 {\n"
        "    let cp = ConstProducer<i32> { item: inferred_add(15, 27) };\n"
        "    println(read_producer(cp));\n"
        "    println(cp.combine_with(\"tag\", true));\n"
        "    let holder = CallbackHolder { op: |a: i32, b: i32|: i32 { return a * 10 + b; } };\n"
        "    println(holder.op(3, 8));\n"
        "    let scale: i32 = 4;\n"
        "    let offset: i32 = 7;\n"
        "    let cap_fn = |v: i32|: i32 { return v * scale + offset; };\n"
        "    println(run_closure(cap_fn, 5));\n"
        "    println(run_closure(plain_double, 9));\n"
        "    return 0;\n"
        "}\n";

    // cp=42; combine_with=11; holder.op(3,8)=38; cap_fn(5)=27; plain_double(9)=18
    CHECK(verifyBackendParity(code, {"42", "11", "38", "27", "18"}, "generics_fnptr_closure_parity"));
}

TEST_CASE("Backend Parity: Phase 3 Borrowed String Slices, Indexing, Equality & C Interop across -O0 to -O3") {
    std::string code =
        "<?php\n"
        "extern \"C\" fn sph_alloc_count(): i64;\n"
        "extern \"C\" fn sph_string_len(s: *u8): i64;\n"
        "fn main(): i32 {\n"
        "    let s: string = \"hello world\";\n"
        "    println(s.len());\n"
        "    println(s[0] as i32);\n"
        "    let sub: string = s[0..5];\n"
        "    let tail: string = s[6..];\n"
        "    println(sub);\n"
        "    println(tail);\n"
        "    if (sub == \"hello\" && tail == \"world\" && sub != tail) {\n"
        "        println(1);\n"
        "    } else {\n"
        "        println(0);\n"
        "    }\n"
        "    let b: &[u8] = str_as_bytes(sub);\n"
        "    let roundtrip: string = str_from_bytes(b);\n"
        "    println(roundtrip);\n"
        "    println(sph_string_len(s as *u8));\n"
        "    println(str_from_raw(str_as_ptr(s), 5));\n"
        "\n"
        "    // Verify slicing/indexing performs zero heap allocations in loops\n"
        "    let alloc_before: i64 = sph_alloc_count();\n"
        "    let mut sum: i32 = 0;\n"
        "    let mut i: i32 = 0;\n"
        "    while (i < 50) {\n"
        "        let piece: string = s[0..5];\n"
        "        sum = sum + (piece[1] as i32);\n"
        "        i = i + 1;\n"
        "    }\n"
        "    let alloc_after: i64 = sph_alloc_count();\n"
        "    println(alloc_after - alloc_before);\n"
        "    println(sum);\n"
        "    return 0;\n"
        "}\n";

    // 'h'=104, 'e'=101; 50*101=5050
    CHECK(verifyBackendParity(code, {"11", "104", "hello", "world", "1", "hello", "11", "hello", "0", "5050"}, "phase3_string_slice_interop"));
}

TEST_CASE("Backend Parity: Phase 3 StringBuf, Zero-Heap FmtBuf, format() & Frame Loop Leak Audit across -O0 to -O3") {
    std::string code =
        "<?php\n"
        "extern \"C\" fn sph_alloc_count(): i64;\n"
        "extern \"C\" fn sph_free_count(): i64;\n"
        "extern \"C\" fn sph_current_bytes(): i64;\n"
        "extern \"C\" fn sph_string_len(s: *u8): i64;\n"
        "fn build_label(idx: i32, ok: bool): StringBuf {\n"
        "    return format(\"id={} ok={}\", idx, ok);\n"
        "}\n"
        "fn work_strings(): i64 {\n"
        "    let sb = StringBuf::from(\"start\");\n"
        "    sb.push_str(\"-\");\n"
        "    sb.push_i32(7);\n"
        "    println(sb);\n"
        "    let cp = sb.clone();\n"
        "    sb.clear();\n"
        "    sb.push_bool(false);\n"
        "    println(cp.as_str());\n"
        "    println(sb.as_str());\n"
        "    let cstr_len: i64 = sph_string_len(str_as_ptr(cp));\n"
        "    println(cstr_len);\n"
        "\n"
        "    let mut frame: i32 = 0;\n"
        "    while (frame < 20) {\n"
        "        let fmsg = build_label(frame, true);\n"
        "        if (frame == 19) {\n"
        "            println(fmsg.as_str());\n"
        "        }\n"
        "        frame = frame + 1;\n"
        "    }\n"
        "\n"
        "    // Zero-heap FmtBuf simulated frame formatting loop\n"
        "    let a_before: i64 = sph_alloc_count();\n"
        "    let mut last_len: i64 = 0;\n"
        "    let mut f: i32 = 0;\n"
        "    while (f < 100) {\n"
        "        let fb = FmtBuf::new();\n"
        "        fb.push_str(\"fps:\");\n"
        "        fb.push_i32(60 + f);\n"
        "        last_len = fb.len();\n"
        "        if (f == 99) {\n"
        "            println(fb.as_str());\n"
        "        }\n"
        "        f = f + 1;\n"
        "    }\n"
        "    let a_after: i64 = sph_alloc_count();\n"
        "    println(a_after - a_before);\n"
        "    return last_len;\n"
        "}\n"
        "fn main(): i32 {\n"
        "    let base_bytes: i64 = sph_current_bytes();\n"
        "    let base_diff: i64 = sph_alloc_count() - sph_free_count();\n"
        "    let last_len: i64 = work_strings();\n"
        "    let end_bytes: i64 = sph_current_bytes();\n"
        "    let end_diff: i64 = sph_alloc_count() - sph_free_count();\n"
        "    println(last_len);\n"
        "    println(end_bytes - base_bytes);\n"
        "    println(end_diff - base_diff);\n"
        "    return 0;\n"
        "}\n";

    CHECK(verifyBackendParity(code, {"start-7", "start-7", "false", "7", "id=19 ok=true", "fps:159", "0", "7", "0", "0"}, "phase3_stringbuf_fmtbuf_leak_audit"));
}

TEST_CASE("Backend Parity: Phase 3 Deterministic Drop, Defer, Return, ?, Break/Continue, Conditional Move & Nested Drop across -O0 to -O3") {
    std::string code =
        "<?php\n"
        "extern \"C\" fn sph_alloc_count(): i64;\n"
        "extern \"C\" fn sph_free_count(): i64;\n"
        "extern \"C\" fn sph_current_bytes(): i64;\n"
        "class Tracked implements Drop {\n"
        "    id: i32,\n"
        "    fn drop(): void {\n"
        "        println(this.id);\n"
        "    }\n"
        "}\n"
        "struct Bundle {\n"
        "    t: Tracked,\n"
        "    sb: StringBuf,\n"
        "}\n"
        "fn sink_buf(sb: StringBuf): i64 {\n"
        "    return sb.len();\n"
        "}\n"
        "fn try_helper(fail: bool): Result<StringBuf, i32> {\n"
        "    let guard = Tracked { id: 301 };\n"
        "    let sb = StringBuf::from(\"okval\");\n"
        "    if (fail) {\n"
        "        return Err(42);\n"
        "    }\n"
        "    return Ok(sb);\n"
        "}\n"
        "fn propagate_test(fail: bool): Result<i64, i32> {\n"
        "    let outer_guard = Tracked { id: 401 };\n"
        "    let res = try_helper(fail)?;\n"
        "    return Ok(res.len());\n"
        "}\n"
        "fn conditional_move_and_rebind(take_it: bool): i64 {\n"
        "    let mut sb = StringBuf::from(\"first\");\n"
        "    sb = StringBuf::from(\"second\");\n"
        "    if (take_it) {\n"
        "        let n = sink_buf(sb);\n"
        "        return n;\n"
        "    }\n"
        "    return sb.len();\n"
        "}\n"
        "fn nonret_cond_move(take_it: bool): void {\n"
        "    let sb = StringBuf::from(\"cond\");\n"
        "    if (take_it) {\n"
        "        let _n = sink_buf(sb);\n"
        "    }\n"
        "}\n"
        "fn main(): i32 {\n"
        "    let base_bytes: i64 = sph_current_bytes();\n"
        "    let base_diff: i64 = sph_alloc_count() - sph_free_count();\n"
        "    nonret_cond_move(true);\n"
        "    nonret_cond_move(false);\n"
        "    {\n"
        "        let a = Tracked { id: 101 };\n"
        "        defer { println(102); }\n"
        "        let b = Tracked { id: 103 };\n"
        "    }\n"
        "    // Loop break/continue drops\n"
        "    let mut i: i32 = 0;\n"
        "    while (i < 3) {\n"
        "        let lt = Tracked { id: 200 + i };\n"
        "        let lbuf = StringBuf::from(\"loop\");\n"
        "        i = i + 1;\n"
        "        if (i == 1) { continue; }\n"
        "        if (i == 2) { break; }\n"
        "    }\n"
        "    let r_ok = propagate_test(false);\n"
        "    println(r_ok.unwrap());\n"
        "    let r_err = propagate_test(true);\n"
        "    println(r_err.unwrap_err());\n"
        "    println(conditional_move_and_rebind(true));\n"
        "    println(conditional_move_and_rebind(false));\n"
        "    {\n"
        "        let bun = Bundle { t: Tracked { id: 501 }, sb: StringBuf::from(\"nested\") };\n"
        "        let boxed: Box<Tracked> = Box::new(Tracked { id: 502 });\n"
        "        let arr: [StringBuf; 2] = [StringBuf::from(\"x\"), StringBuf::from(\"y\")];\n"
        "        let opt: Option<StringBuf> = Some(StringBuf::from(\"opt\"));\n"
        "    }\n"
        "    let end_bytes: i64 = sph_current_bytes();\n"
        "    let end_diff: i64 = sph_alloc_count() - sph_free_count();\n"
        "    println(end_bytes - base_bytes);\n"
        "    println(end_diff - base_diff);\n"
        "    return 0;\n"
        "}\n";

    // Order breakdown:
    // Block 1 LIFO: b(103), defer(102), a(101)
    // Loop i=0->1 continue: 200; i=1->2 break: 201
    // propagate_test(false): try_helper drops 301, returns Ok(sb); propagate_test drops 401, res
    // r_ok.unwrap() prints 5
    // propagate_test(true): try_helper drops 301 on Err(42); propagate_test drops 401 on ?; r_err.unwrap_err() prints 42
    // conditional_move_and_rebind(true): prints 6
    // conditional_move_and_rebind(false): prints 6
    // Nested block LIFO: opt, arr, boxed(502), bun(501)
    // Leak audit: base_bytes==end_bytes (0), alloc-free diff (0)
    CHECK(verifyBackendParity(code,
        {"103", "102", "101", "200", "201", "301", "401", "5", "301", "401", "42", "6", "6", "502", "501", "0", "0"},
        "phase3_drop_lifecycle_parity"));
}

} // namespace sph
