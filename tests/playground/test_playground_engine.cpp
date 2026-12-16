#include "common/test_framework.hpp"
#include "compiler/ir/IRInterpreter.hpp"
#include "compiler/lsp/Json.hpp"
#include "compiler/playground/PlaygroundEngine.hpp"
#include <fstream>
#include <sstream>
#include <string>

namespace {

std::string readFileText(const std::string& path) {
    std::ifstream ifs(path);
    std::ostringstream ss;
    ss << ifs.rdbuf();
    return ss.str();
}

} // namespace

TEST_CASE("PlaygroundEngine executes hello.sph and emits x86_64 + LLVM IR") {
    std::string src = readFileText("examples/hello.sph");
    CHECK(!src.empty());

    sph::PlaygroundRequest req;
    req.source = src;
    req.filename = "examples/hello.sph";
    req.optLevel = sph::OptimizationLevel::O3;
    req.targetTriple = "x86_64-linux";
    req.runExecution = true;

    auto res = sph::PlaygroundEngine::evaluate(req);
    CHECK(res.compiled);
    CHECK(res.executed);
    CHECK_EQ(res.exitCode, int64_t(0));
    CHECK_EQ(res.stdoutText, "300\n");
    CHECK(res.x86Asm.find(".globl main") != std::string::npos);
    CHECK(res.llvmIr.find("define i32 @main()") != std::string::npos);
    CHECK(!res.sphirBefore.empty());
    CHECK(!res.sphirAfter.empty());
    CHECK(!res.astText.empty());
}

TEST_CASE("PlaygroundEngine executes flagship_showcase.sph with structs, enums, and f32x4 SIMD") {
    std::string src = readFileText("examples/flagship_showcase.sph");
    CHECK(!src.empty());

    sph::PlaygroundRequest req;
    req.source = src;
    req.filename = "examples/flagship_showcase.sph";
    req.optLevel = sph::OptimizationLevel::O2;
    req.targetTriple = "x86_64-windows";
    req.runExecution = true;

    auto res = sph::PlaygroundEngine::evaluate(req);
    CHECK(res.compiled);
    CHECK(res.executed);
    CHECK(res.stdoutText.find("150\n") != std::string::npos);
    CHECK(res.stdoutText.find("420\n") != std::string::npos);
    CHECK(res.stdoutText.find("f32x4(11.5, 22.5, 33.5, 44.5)") != std::string::npos);
    CHECK(res.stdoutText.find("999\n") != std::string::npos);
}

TEST_CASE("PlaygroundEngine executes dynamic PHP mode and var_dump") {
    std::string src = readFileText("examples/php_array.sph");
    CHECK(!src.empty());

    sph::PlaygroundRequest req;
    req.source = src;
    req.filename = "examples/php_array.sph";
    req.dynamicMode = true;
    req.runExecution = true;

    auto res = sph::PlaygroundEngine::evaluate(req);
    CHECK(res.compiled);
    CHECK(res.executed);
    CHECK(res.stdoutText.find("Name: Alice\n") != std::string::npos);
    CHECK(res.stdoutText.find("Updated Role: SuperAdmin\n") != std::string::npos);
    CHECK(res.stdoutText.find("array(2)") != std::string::npos);
}

TEST_CASE("PlaygroundEngine imports stdlib modules and runs Box escape analysis") {
    sph::PlaygroundRequest req;
    req.source =
        "<?php\n"
        "import \"std/core.sph\";\n"
        "struct Pair { a: i32, b: i32 }\n"
        "fn main(): i32 {\n"
        "    mut sum: i32 = 0;\n"
        "    mut i: i32 = 0;\n"
        "    while (i < 5) {\n"
        "        let p = Box::new(Pair { a: i, b: i * 2 });\n"
        "        sum = sum + max_i32(p.a, p.b);\n"
        "        i = i + 1;\n"
        "    }\n"
        "    println(sum);\n"
        "    return 0;\n"
        "}\n";
    req.optLevel = sph::OptimizationLevel::O3;
    req.runExecution = true;

    auto res = sph::PlaygroundEngine::evaluate(req);
    CHECK(res.compiled);
    CHECK(res.executed);
    CHECK_EQ(res.stdoutText, "20\n");
}

TEST_CASE("PlaygroundEngine guards infinite loops via step fuel and reports diagnostics") {
    sph::PlaygroundRequest loopReq;
    loopReq.source =
        "<?php\n"
        "fn main(): i32 {\n"
        "    while (true) {}\n"
        "    return 0;\n"
        "}\n";
    loopReq.maxSteps = 500;
    loopReq.runExecution = true;

    auto loopRes = sph::PlaygroundEngine::evaluate(loopReq);
    CHECK(loopRes.compiled);
    CHECK(!loopRes.executed);
    CHECK(loopRes.timedOut);

    std::string badJson = sph::PlaygroundEngine::evaluateJson(R"({"source":"<?php fn main(): i32 { return \"oops\"; }","run":true})");
    auto parsed = sph::lsp::JsonValue::parse(badJson);
    CHECK(!parsed["compiled"].asBool(true));
    CHECK(!parsed["diagnostics"].asArray().empty());
}

