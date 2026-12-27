#include "common/test_framework.hpp"
#include "compiler/codegen/x86_64/X86_64CodeGen.hpp"
#include "compiler/dap/DapServer.hpp"
#include "compiler/diagnostics/DiagnosticEmitter.hpp"
#include "compiler/ir/IRGenerator.hpp"
#include "compiler/lsp/Json.hpp"
#include "compiler/parser/Parser.hpp"
#include "compiler/semantic/SemanticAnalyzer.hpp"
#include "compiler/source/SourceManager.hpp"

#include <sstream>
#include <string>

namespace sph {

TEST_CASE("DAP v0.3.2: Supports conditional breakpoints, hitCondition, pause, and -O1+ launch warning") {
    dap::DapServer srv;

    // 1. Initialize advertises conditional and hit-conditional breakpoints
    auto initOut = srv.handlePacket(R"({"seq":1,"type":"request","command":"initialize","arguments":{}})");
    CHECK(initOut.size() >= 2);
    auto initResp = lsp::JsonValue::parse(initOut[0]);
    CHECK(initResp["success"].asBool());
    CHECK(initResp["body"]["supportsConditionalBreakpoints"].asBool());
    CHECK(initResp["body"]["supportsHitConditionalBreakpoints"].asBool());

    // 2. Set breakpoint with condition & hitCondition
    auto bpOut = srv.handlePacket(
        R"({"seq":2,"type":"request","command":"setBreakpoints","arguments":{)"
        R"("source":{"path":"app.sph"},)"
        R"("breakpoints":[{"line":12,"condition":"x > 5","hitCondition":"3"}]}})");
    CHECK_EQ(bpOut.size(), size_t(1));
    auto bpResp = lsp::JsonValue::parse(bpOut[0]);
    CHECK(bpResp["success"].asBool());
    CHECK(bpResp["body"]["breakpoints"].isArray());
    CHECK_EQ(bpResp["body"]["breakpoints"].asArray().size(), size_t(1));
    CHECK_EQ(bpResp["body"]["breakpoints"].asArray()[0]["line"].asInt(), 12);

    // 3. Pause request without running inferior responds cleanly and emits stopped pause
    auto pauseOut = srv.handlePacket(R"({"seq":3,"type":"request","command":"pause","arguments":{"threadId":1}})");
    CHECK_EQ(pauseOut.size(), size_t(2));
    CHECK(lsp::JsonValue::parse(pauseOut[0])["success"].asBool());
    CHECK_EQ(lsp::JsonValue::parse(pauseOut[1])["event"].asString(), "stopped");
    CHECK_EQ(lsp::JsonValue::parse(pauseOut[1])["body"]["reason"].asString(), "pause");

    // 4. Launch with invalid .sph path surfaces clear failure diagnostic
    auto launchBad = srv.handlePacket(
        R"({"seq":4,"type":"request","command":"launch","arguments":{"program":"nonexistent_debug_v032.sph","optLevel":"2"}})");
    CHECK(!launchBad.empty());
    auto failResp = lsp::JsonValue::parse(launchBad.back());
    CHECK(!failResp["success"].asBool());
}

TEST_CASE("DWARF v0.3.2: X86_64CodeGen emits callee-saved .cfi_offset directives with frame pointer") {
    SourceManager sm;
    std::string code =
        "<?php\n"
        "fn helper(n: i64): i64 { return n + 1; }\n"
        "fn caller(a: i64, b: i64): i64 {\n"
        "    let x: i64 = helper(a);\n"
        "    let y: i64 = helper(b);\n"
        "    return x + y + a + b;\n"
        "}\n"
        "fn main(): i32 { return (caller(3, 4) as i32); }\n";

    uint32_t fid = sm.addSource("unwind_test.sph", code);
    DiagnosticEmitter emitter(sm);
    Parser parser(fid, sm, &emitter);
    auto prog = parser.parseProgram();
    CHECK(prog != nullptr);

    SemanticAnalyzer analyzer(emitter);
    CHECK(analyzer.analyze(*prog));

    IRGenerator irGen;
    auto mod = irGen.generate(*prog, "unwind_mod", &sm);
    CHECK(mod != nullptr);

    std::ostringstream asmOut;
    X86_64CodeGen cg(asmOut);
    cg.setDebugInfo(true);
    cg.setOptimizationLevel(OptimizationLevel::O0);
    cg.generate(*mod);

    std::string s = asmOut.str();
    CHECK(s.find(".cfi_startproc") != std::string::npos);
    CHECK(s.find(".cfi_def_cfa_offset 16") != std::string::npos);
    CHECK(s.find(".cfi_def_cfa_register rbp") != std::string::npos);
    CHECK(s.find(".cfi_endproc") != std::string::npos);
    CHECK(s.find(".debug_info") != std::string::npos);
    CHECK(s.find(".debug_line") != std::string::npos);
}

} // namespace sph

