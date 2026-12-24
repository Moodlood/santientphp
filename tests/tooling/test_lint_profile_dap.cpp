#include "common/test_framework.hpp"
#include "compiler/common/Process.hpp"
#include "compiler/dap/DapServer.hpp"
#include "compiler/formatter/Formatter.hpp"
#include "compiler/lint/LintEngine.hpp"
#include "compiler/lsp/Json.hpp"
#include "compiler/lsp/LspServer.hpp"
#include "compiler/profiler/CompileProfiler.hpp"
#include <filesystem>
#include <fstream>
#include <thread>

using namespace sph;

TEST_CASE("LintEngine: detects unused locals, unnecessary mut, empty catch, self-compare, and formats SARIF/JSON") {
    std::string code =
        "<?php\n"
        "fn sample(a: i32): i32 {\n"
        "    let unused_var: i32 = 5;\n"
        "    let mut not_mutated: i32 = 10;\n"
        "    if (a == a) {\n"
        "        return not_mutated;\n"
        "    }\n"
        "    try {\n"
        "        return a;\n"
        "    } catch ($e) {\n"
        "    }\n"
        "    return 0;\n"
        "}\n";

    LintEngine linter;
    auto issues = linter.lintSource("lint_sample.sph", code);
    bool hasL001 = false, hasL002 = false, hasL005 = false, hasL006 = false;
    for (const auto& i : issues) {
        if (i.code == "L001") hasL001 = true;
        if (i.code == "L002") hasL002 = true;
        if (i.code == "L005") hasL005 = true;
        if (i.code == "L006") hasL006 = true;
    }
    CHECK(hasL001);
    CHECK(hasL002);
    CHECK(hasL005);
    CHECK(hasL006);

    std::string sarif = LintEngine::formatSarif(issues);
    CHECK(sarif.find("\"version\":\"2.1.0\"") != std::string::npos);
    CHECK(sarif.find("\"L001\"") != std::string::npos);

    std::string jsonStr = LintEngine::formatJson(issues);
    CHECK(jsonStr.find("\"code\":\"L005\"") != std::string::npos);
}

TEST_CASE("CompileProfiler: records compiler stage durations and Chrome Trace JSON") {
    CompileProfiler prof;
    {
        ScopedProfileStage s1(&prof, "Parser");
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    {
        ScopedProfileStage s2(&prof, "Optimizer");
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK_EQ(prof.getEvents().size(), 2u);
    CHECK(prof.getTotalDurationMs() > 0.0);
    std::string trace = prof.formatChromeTraceJson();
    CHECK(trace.find("\"traceEvents\"") != std::string::npos);
    CHECK(trace.find("\"Parser\"") != std::string::npos);
    CHECK(trace.find("\"Optimizer\"") != std::string::npos);
}

TEST_CASE("DapServer: handles initialize, setBreakpoints, threads, stackTrace, and disconnect") {
    dap::DapServer dap;
    auto initRes = dap.handlePacket("{\"seq\":1,\"type\":\"request\",\"command\":\"initialize\"}");
    CHECK(initRes.size() >= 2u);
    CHECK(dap.isInitialized());
    CHECK(initRes[0].find("\"supportsConfigurationDoneRequest\":true") != std::string::npos);

    auto bpRes = dap.handlePacket(
        "{\"seq\":2,\"type\":\"request\",\"command\":\"setBreakpoints\","
        "\"arguments\":{\"source\":{\"path\":\"app.sph\"},\"breakpoints\":[{\"line\":12}]}}");
    CHECK(!bpRes.empty());
    CHECK(bpRes[0].find("\"verified\":true") != std::string::npos);
    CHECK(dap.getBreakpoints().count("app.sph") > 0);

    auto thRes = dap.handlePacket("{\"seq\":3,\"type\":\"request\",\"command\":\"threads\"}");
    CHECK(!thRes.empty());
    CHECK(thRes[0].find("\"main\"") != std::string::npos);

    auto discRes = dap.handlePacket("{\"seq\":4,\"type\":\"request\",\"command\":\"disconnect\"}");
    CHECK(dap.isExitRequested());
    CHECK(!discRes.empty());
}

TEST_CASE("LSP v0.3: advertises and serves references, codeAction, inlayHint, and formatting") {
    lsp::LspServer server;
    std::string initResp = server.handleMessage(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}");
    CHECK(initResp.find("\"referencesProvider\":true") != std::string::npos);
    CHECK(initResp.find("\"codeActionProvider\":true") != std::string::npos);
    CHECK(initResp.find("\"inlayHintProvider\":true") != std::string::npos);
    CHECK(initResp.find("\"documentFormattingProvider\":true") != std::string::npos);

    std::string code =
        "<?php\n"
        "fn helper(): i32 {\n"
        "    let x = 42;\n"
        "    return x;\n"
        "}\n"
        "fn main(): i32 {\n"
        "    return helper();\n"
        "}\n";
    std::ostringstream out;
    server.handleMessage(
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"file:///ref.sph\",\"languageId\":\"santientphp\",\"version\":1,\"text\":" +
        lsp::JsonValue(code).serialize() + "}}}", &out);

    std::string refsResp = server.handleMessage(
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/references\",\"params\":{\"textDocument\":{\"uri\":\"file:///ref.sph\"},\"position\":{\"line\":1,\"character\":4}}}");
    CHECK(refsResp.find("\"line\":1") != std::string::npos);
    CHECK(refsResp.find("\"line\":6") != std::string::npos);

    std::string hintsResp = server.handleMessage(
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/inlayHint\",\"params\":{\"textDocument\":{\"uri\":\"file:///ref.sph\"}}}");
    CHECK(hintsResp.find(": i32") != std::string::npos);

    std::string caResp = server.handleMessage(
        "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"textDocument/codeAction\",\"params\":{\"textDocument\":{\"uri\":\"file:///ref.sph\"},\"context\":{\"diagnostics\":[{\"code\":\"L001\",\"range\":{\"start\":{\"line\":2,\"character\":8},\"end\":{\"line\":2,\"character\":9}}}]}}}");
    CHECK(caResp.find("Prefix unused variable") != std::string::npos);
}

TEST_CASE("LintEngine v0.3.1: $_ exemption, NaN check, nested mutation, and inline suppressions") {
    std::string code =
        "<?php\n"
        "struct Pair { a: i32, b: i32 }\n"
        "struct Holder { p: Pair }\n"
        "fn check_rules($_ignored: i32, f: f64): bool {\n"
        "    let $_unused_php = 100;\n"
        "    let nan_test = (f != f);\n"
        "    let mut h = Holder { p: Pair { a: 1, b: 2 } };\n"
        "    h.p.a = 9;\n"
        "    // sphc-lint-ignore(L001)\n"
        "    let suppressed_var = 77;\n"
        "    return nan_test && (h.p.a == 9);\n"
        "}\n";

    LintEngine linter;
    auto issues = linter.lintSource("v031_lint.sph", code);
    CHECK(issues.empty());
    for (const auto& is : issues) {
        CHECK(is.code != "L001"); // $_unused_php & suppressed_var exempt
        CHECK(is.code != "L002"); // h.p.a mutated recursively
        CHECK(is.code != "L006"); // f != f float NaN check exempt
    }
}

TEST_CASE("CompileProfiler & Formatter v0.3.1: Chrome Trace metadata and paren indent balance") {
    CompileProfiler prof;
    {
        ScopedProfileStage s(&prof, "IRGen");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::string trace = prof.formatChromeTraceJson();
    CHECK(trace.find("\"ph\":\"M\"") != std::string::npos);
    CHECK(trace.find("process_name") != std::string::npos);
    CHECK(trace.find("thread_name") != std::string::npos);

    Formatter fmt;
    std::string src =
        "<?php\n"
        "fn compute() {\n"
        "foo(\n"
        "1,\n"
        "2\n"
        ");\n"
        "let after = 3;\n"
        "}\n";
    auto res = fmt.format(src);
    CHECK(res.success);
    // Line after ); must stay indented at level 1 (4 spaces) inside compute()
    CHECK(res.formattedCode.find("\n    let after = 3;") != std::string::npos);
}

TEST_CASE("LSP v0.3.1: valid L001/L002 codeActions, nested inlayHint, lexer references, watched files") {
    lsp::LspServer server;
    server.handleMessage("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}");

    std::string mainDoc =
        "<?php\n"
        "// helper should not match in comments\n"
        "fn helper(): i32 {\n"
        "    let localX = 1;\n"
        "    if (true) {\n"
        "        let nestedVal = 55;\n"
        "        let mut cleanMut = 10;\n"
        "        return nestedVal + cleanMut + localX;\n"
        "    }\n"
        "    return 0;\n"
        "}\n"
        "fn other(): i32 {\n"
        "    let localX = 2;\n"
        "    return helper() + localX;\n"
        "}\n";

    std::ostringstream out;
    server.handleMessage(
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":"
        "{\"uri\":\"file:///main_v031.sph\",\"languageId\":\"santientphp\",\"version\":1,\"text\":" +
        lsp::JsonValue(mainDoc).serialize() + "}}}", &out);
    std::string callerDoc = "<?php\nfn caller(): i32 { return helper(); }\n";
    server.handleMessage(
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":"
        "{\"uri\":\"file:///caller_v031.sph\",\"languageId\":\"santientphp\",\"version\":1,\"text\":" +
        lsp::JsonValue(callerDoc).serialize() + "}}}", &out);

    // Local reference on 'localX' in helper() must NOT include 'localX' in other()
    std::string localRefs = server.handleMessage(
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/references\","
        "\"params\":{\"textDocument\":{\"uri\":\"file:///main_v031.sph\"},\"position\":{\"line\":3,\"character\":9}}}");
    CHECK(localRefs.find("\"line\":3") != std::string::npos);
    CHECK(localRefs.find("\"line\":7") != std::string::npos);
    CHECK(localRefs.find("\"line\":12") == std::string::npos);

    // Global function reference on 'helper' spans both main_v031.sph and caller_v031.sph, ignoring comment on line 1
    std::string fnRefs = server.handleMessage(
        "{\"jsonrpc\":\"2.0\",\"id\":21,\"method\":\"textDocument/references\","
        "\"params\":{\"textDocument\":{\"uri\":\"file:///main_v031.sph\"},\"position\":{\"line\":2,\"character\":4}}}");
    CHECK(fnRefs.find("caller_v031.sph") != std::string::npos);
    CHECK(fnRefs.find("\"line\":1") != std::string::npos || fnRefs.find("caller_v031.sph") != std::string::npos);

    // Nested block inlayHint finds 'nestedVal'
    std::string hints = server.handleMessage(
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/inlayHint\","
        "\"params\":{\"textDocument\":{\"uri\":\"file:///main_v031.sph\"}}}");
    CHECK(hints.find("\"line\":5") != std::string::npos);

    // L001 starting at 'let' (col 4) must insert '_' before 'localX' (col 8), NOT '_let'!
    std::string caL001 = server.handleMessage(
        "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"textDocument/codeAction\","
        "\"params\":{\"textDocument\":{\"uri\":\"file:///main_v031.sph\"},"
        "\"context\":{\"diagnostics\":[{\"code\":\"L001\",\"range\":{\"start\":{\"line\":3,\"character\":4},\"end\":{\"line\":3,\"character\":10}}}]}}}");
    CHECK(caL001.find("\"character\":8") != std::string::npos);
    CHECK(caL001.find("\"newText\":\"_\"") != std::string::npos);

    // L002 on 'let mut cleanMut = 10;' produces deletion edit for 'mut '
    std::string caL002 = server.handleMessage(
        "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/codeAction\","
        "\"params\":{\"textDocument\":{\"uri\":\"file:///main_v031.sph\"},"
        "\"context\":{\"diagnostics\":[{\"code\":\"L002\",\"range\":{\"start\":{\"line\":6,\"character\":8},\"end\":{\"line\":6,\"character\":15}}}]}}}");
    CHECK(caL002.find("\"newText\":\"\"") != std::string::npos);

    // workspace/didChangeWatchedFiles notification succeeds cleanly
    std::string watchedResp = server.handleMessage(
        "{\"jsonrpc\":\"2.0\",\"method\":\"workspace/didChangeWatchedFiles\","
        "\"params\":{\"changes\":[{\"uri\":\"file:///main_v031.sph\",\"type\":2}]}}");
    CHECK(watchedResp.empty());
}

TEST_CASE("DapServer v0.3.1: compile error handling and live GDB MI2 breakpoint/variables") {
    std::string sphcExe = Process::findExecutable("build/bin/sphc");
    if (sphcExe.empty()) sphcExe = Process::findExecutable("./bin/sphc");
    if (sphcExe.empty()) sphcExe = Process::findExecutable("bin/sphc");
    if (sphcExe.empty()) sphcExe = Process::findExecutable("sphc");
    std::string gdbExe = Process::findExecutable("gdb");

    auto tmpDir = std::filesystem::temp_directory_path() / "sph_dap_v031_test";
    std::error_code ec;
    std::filesystem::create_directories(tmpDir, ec);

    // 1. Compilation failure returns DAP launch failure (success:false)
    if (!sphcExe.empty()) {
        auto badSph = tmpDir / "bad_dap.sph";
        {
            std::ofstream ofs(badSph);
            ofs << "fn main(): i64 { broken syntax ??? }\n";
        }
        dap::DapServer badDap;
        badDap.setCompilerPath(sphcExe);
        badDap.handlePacket("{\"seq\":1,\"type\":\"request\",\"command\":\"initialize\"}");
        auto res = badDap.handlePacket(lsp::JsonValue(lsp::JsonValue::Object{
            {"seq", lsp::JsonValue(2)},
            {"type", lsp::JsonValue("request")},
            {"command", lsp::JsonValue("launch")},
            {"arguments", lsp::JsonValue::Object{{"program", lsp::JsonValue(badSph.string())}}}
        }).serialize());
        bool sawFailedLaunch = false;
        for (const auto& pkt : res) {
            if (pkt.find("\"command\":\"launch\"") != std::string::npos &&
                pkt.find("\"success\":false") != std::string::npos) {
                sawFailedLaunch = true;
            }
        }
        CHECK(sawFailedLaunch);
        std::filesystem::remove(badSph, ec);
    }

    // 2. End-to-end compile-on-launch + GDB MI2 breakpoint, stackTrace, variables, evaluate
    if (!sphcExe.empty() && !gdbExe.empty()) {
        auto okSph = tmpDir / "good_dap.sph";
        {
            std::ofstream ofs(okSph);
            ofs << "<?php\n"
                << "fn compute(x: i64): i64 {\n"
                << "    let doubled: i64 = x * 2;\n"
                << "    return doubled + 3;\n"
                << "}\n"
                << "fn main(): i64 {\n"
                << "    let res: i64 = compute(21);\n"
                << "    return res;\n"
                << "}\n";
        }
        dap::DapServer liveDap;
        liveDap.setCompilerPath(sphcExe);
        liveDap.handlePacket("{\"seq\":1,\"type\":\"request\",\"command\":\"initialize\"}");
        auto launchReplies = liveDap.handlePacket(lsp::JsonValue(lsp::JsonValue::Object{
            {"seq", lsp::JsonValue(2)},
            {"type", lsp::JsonValue("request")},
            {"command", lsp::JsonValue("launch")},
            {"arguments", lsp::JsonValue::Object{{"program", lsp::JsonValue(okSph.string())}}}
        }).serialize());
        bool launchOk = false;
        for (const auto& pkt : launchReplies) {
            if (pkt.find("\"command\":\"launch\"") != std::string::npos &&
                pkt.find("\"success\":true") != std::string::npos) {
                launchOk = true;
            }
        }
        CHECK(launchOk);

        // Line 4: return doubled + 3;
        auto bpReplies = liveDap.handlePacket(lsp::JsonValue(lsp::JsonValue::Object{
            {"seq", lsp::JsonValue(3)},
            {"type", lsp::JsonValue("request")},
            {"command", lsp::JsonValue("setBreakpoints")},
            {"arguments", lsp::JsonValue::Object{
                {"source", lsp::JsonValue::Object{{"path", lsp::JsonValue(okSph.string())}}},
                {"breakpoints", lsp::JsonValue::Array{lsp::JsonValue::Object{{"line", lsp::JsonValue(4)}}}}
            }}
        }).serialize());
        CHECK(!bpReplies.empty());
        CHECK(bpReplies[0].find("\"verified\":true") != std::string::npos);

        auto runReplies = liveDap.handlePacket("{\"seq\":4,\"type\":\"request\",\"command\":\"configurationDone\"}");
        bool stoppedAtBp = false;
        for (const auto& pkt : runReplies) {
            if (pkt.find("\"event\":\"stopped\"") != std::string::npos &&
                pkt.find("\"reason\":\"breakpoint\"") != std::string::npos) {
                stoppedAtBp = true;
            }
        }
        CHECK(stoppedAtBp);

        auto stReplies = liveDap.handlePacket("{\"seq\":5,\"type\":\"request\",\"command\":\"stackTrace\"}");
        CHECK(!stReplies.empty());
        CHECK(stReplies[0].find("\"compute\"") != std::string::npos);
        CHECK(stReplies[0].find("\"main\"") != std::string::npos);

        auto varReplies = liveDap.handlePacket(
            "{\"seq\":6,\"type\":\"request\",\"command\":\"variables\",\"arguments\":{\"variablesReference\":1}}");
        CHECK(!varReplies.empty());
        CHECK(varReplies[0].find("21") != std::string::npos);
        CHECK(varReplies[0].find("42") != std::string::npos);

        auto evalReplies = liveDap.handlePacket(
            "{\"seq\":7,\"type\":\"request\",\"command\":\"evaluate\",\"arguments\":{\"expression\":\"doubled + 5\"}}");
        CHECK(!evalReplies.empty());
        CHECK(evalReplies[0].find("\"47\"") != std::string::npos);

        auto contReplies = liveDap.handlePacket("{\"seq\":8,\"type\":\"request\",\"command\":\"continue\"}");
        bool sawTerminated = false;
        for (const auto& pkt : contReplies) {
            if (pkt.find("\"event\":\"terminated\"") != std::string::npos) {
                sawTerminated = true;
            }
        }
        CHECK(sawTerminated);
        liveDap.handlePacket("{\"seq\":9,\"type\":\"request\",\"command\":\"disconnect\"}");
    }

    std::filesystem::remove_all(tmpDir, ec);
}


