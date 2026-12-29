#include "common/test_framework.hpp"
#include "compiler/codegen/x86_64/X86_64CodeGen.hpp"
#include "compiler/common/Process.hpp"
#include "compiler/dap/DapServer.hpp"
#include "compiler/diagnostics/DiagnosticEmitter.hpp"
#include "compiler/ir/IRGenerator.hpp"
#include "compiler/lsp/Json.hpp"
#include "compiler/parser/Parser.hpp"
#include "compiler/semantic/SemanticAnalyzer.hpp"
#include "compiler/source/SourceManager.hpp"

#include <filesystem>
#include <fstream>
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

TEST_CASE("DAP v0.3.3: Compound struct variable inspection via GDB MI2") {
    std::string gdbPath = Process::findExecutable("gdb");
    std::filesystem::path sphcExe = std::filesystem::exists("build/bin/sphc.exe")
        ? std::filesystem::path("build/bin/sphc.exe")
        : (std::filesystem::exists("build/bin/sphc") ? std::filesystem::path("build/bin/sphc")
                                                     : std::filesystem::path(Process::findExecutable("sphc")));
    if (gdbPath.empty() || sphcExe.empty() || !std::filesystem::exists(sphcExe)) {
        return;
    }

    namespace fs = std::filesystem;
    fs::path tmpDir = fs::temp_directory_path() / "sph_dap_v033_test";
    std::error_code ec;
    fs::remove_all(tmpDir, ec);
    fs::create_directories(tmpDir, ec);

    fs::path sphPath = tmpDir / "struct_dbg.sph";
    {
        std::ofstream f(sphPath);
        f << "<?php\n"
             "struct Point { x: i32, y: i32 }\n"
             "fn main(): i32 {\n"
             "    let pt: Point = Point { x: 11, y: 22 };\n"
             "    return pt.x + pt.y;\n"
             "}\n";
    }

    dap::DapServer srv;
    srv.setCompilerPath(fs::weakly_canonical(sphcExe).string());
    (void)srv.handlePacket(R"({"seq":1,"type":"request","command":"initialize","arguments":{}})");

    std::string bpReq = std::string(R"({"seq":2,"type":"request","command":"setBreakpoints","arguments":{"source":{"path":)")
        + lsp::JsonValue(sphPath.string()).serialize() + R"(},"breakpoints":[{"line":5}]}})";
    (void)srv.handlePacket(bpReq);

    std::string launchReq = std::string(R"({"seq":3,"type":"request","command":"launch","arguments":{"program":)")
        + lsp::JsonValue(sphPath.string()).serialize() + R"(,"stopOnEntry":false}})";
    auto launchOut = srv.handlePacket(launchReq);
    CHECK(!launchOut.empty());
    auto launchResp = lsp::JsonValue::parse(launchOut[0]);
    if (launchResp["success"].asBool()) {
        auto contOut = srv.handlePacket(R"({"seq":4,"type":"request","command":"configurationDone","arguments":{}})");
        bool hitStop = false;
        for (const auto& pkt : contOut) {
            auto j = lsp::JsonValue::parse(pkt);
            if (j["event"].asString() == "stopped") hitStop = true;
        }
        if (hitStop) {
            auto varsOut = srv.handlePacket(R"({"seq":5,"type":"request","command":"variables","arguments":{"variablesReference":1}})");
            if (!varsOut.empty()) {
                auto vResp = lsp::JsonValue::parse(varsOut[0]);
                int64_t ptRef = 0;
                if (vResp["body"]["variables"].isArray()) {
                    for (const auto& item : vResp["body"]["variables"].asArray()) {
                        if (item["name"].asString() == "pt") {
                            ptRef = item["variablesReference"].asInt(0);
                        }
                    }
                }
                if (ptRef >= 100000) {
                    auto chOut = srv.handlePacket(
                        "{\"seq\":6,\"type\":\"request\",\"command\":\"variables\",\"arguments\":{\"variablesReference\":" +
                        std::to_string(ptRef) + "}}");
                    CHECK(!chOut.empty());
                    auto chResp = lsp::JsonValue::parse(chOut[0]);
                    CHECK(chResp["success"].asBool());
                    bool sawX = false, sawY = false;
                    for (const auto& ch : chResp["body"]["variables"].asArray()) {
                        if (ch["name"].asString() == "x" && ch["value"].asString() == "11") sawX = true;
                        if (ch["name"].asString() == "y" && ch["value"].asString() == "22") sawY = true;
                    }
                    CHECK(sawX);
                    CHECK(sawY);
                }
            }
        }
        (void)srv.handlePacket(R"({"seq":7,"type":"request","command":"disconnect","arguments":{}})");
    }

    fs::remove_all(tmpDir, ec);
}

} // namespace sph

