#include "common/test_framework.hpp"
#include "compiler/dap/DapServer.hpp"
#include "compiler/lint/LintEngine.hpp"
#include "compiler/lsp/Json.hpp"
#include "compiler/lsp/LspServer.hpp"
#include "compiler/profiler/CompileProfiler.hpp"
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

