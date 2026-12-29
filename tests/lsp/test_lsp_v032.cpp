#include "common/test_framework.hpp"
#include "compiler/lsp/Json.hpp"
#include "compiler/lsp/LspServer.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace sph::lsp {

TEST_CASE("LSP v0.3.2: Incremental didChange edits and error-recovery completion") {
    LspServer server;
    std::ostringstream out;

    // 1. Advertises textDocumentSync = 2 (Incremental) & workspaceSymbolProvider
    auto initResp = JsonValue::parse(server.handleMessage(
        R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})"));
    CHECK_EQ(initResp["result"]["capabilities"]["textDocumentSync"].asInt(), 2);
    CHECK(initResp["result"]["capabilities"]["workspaceSymbolProvider"].asBool());

    // 2. Open valid document
    std::string doc0 =
        "<?php\n"
        "fn compute_alpha(x: i32): i32 { return x + 1; }\n"
        "fn main(): i32 {\n"
        "    return compute_alpha(5);\n"
        "}\n";
    server.handleMessage(
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{"
        "\"textDocument\":{\"uri\":\"file:///inc_test.sph\",\"languageId\":\"sph\",\"version\":1,"
        "\"text\":" + JsonValue(doc0).serialize() + "}}}", &out);

    // 3. Apply ranged incremental edit introducing incomplete syntax mid-typing
    std::string editMsg =
        R"({"jsonrpc":"2.0","method":"textDocument/didChange","params":{)"
        R"("textDocument":{"uri":"file:///inc_test.sph","version":2},)"
        R"("contentChanges":[{"range":{"start":{"line":3,"character":29},"end":{"line":3,"character":29}},)"
        R"("text":"\n    let broken_wip = comp"}]}})";
    out.str("");
    server.handleMessage(editMsg, &out);
    CHECK(out.str().find("publishDiagnostics") != std::string::npos);

    // 4. Autocomplete MUST still suggest compute_alpha and broken_wip despite incomplete edit
    auto compResp = JsonValue::parse(server.handleMessage(
        R"({"jsonrpc":"2.0","id":2,"method":"textDocument/completion","params":{"textDocument":{"uri":"file:///inc_test.sph"},"position":{"line":4,"character":22}}})"));
    CHECK(compResp["result"].isArray());
    bool foundAlpha = false;
    bool foundWip = false;
    for (const auto& it : compResp["result"].asArray()) {
        std::string lbl = it["label"].asString();
        if (lbl == "compute_alpha") foundAlpha = true;
        if (lbl == "broken_wip") foundWip = true;
    }
    CHECK(foundAlpha);
    CHECK(foundWip);
}

TEST_CASE("LSP v0.3.2: workspace/symbol and cross-file import completion, references, and rename") {
    std::filesystem::path wsDir = std::filesystem::temp_directory_path() / "sph_lsp_v032_ws";
    std::error_code ec;
    std::filesystem::remove_all(wsDir, ec);
    std::filesystem::create_directories(wsDir, ec);

    std::filesystem::path libPath = wsDir / "math_mod.sph";
    std::filesystem::path appPath = wsDir / "main_mod.sph";
    std::string libCode = "<?php\nfn imported_mul(a: i64, b: i64): i64 { return a * b; }\n";
    std::string appCode = "<?php\nimport \"math_mod.sph\";\nfn main(): i32 { return (imported_mul(2, 3) as i32); }\n";
    {
        std::ofstream lf(libPath);
        lf << libCode;
    }
    {
        std::ofstream af(appPath);
        af << appCode;
    }

    auto toUri = [](const std::filesystem::path& p) {
        std::string s = std::filesystem::weakly_canonical(p).generic_string();
        if (!s.empty() && s[0] != '/') return "file:///" + s;
        return "file://" + s;
    };
    std::string appUri = toUri(appPath);

    LspServer server;
    server.handleMessage(
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{"
        "\"textDocument\":{\"uri\":" + JsonValue(appUri).serialize() +
        ",\"languageId\":\"sph\",\"version\":1,\"text\":" + JsonValue(appCode).serialize() + "}}}");

    // 1. Completion in main_mod sees imported_mul from math_mod.sph
    auto compResp = JsonValue::parse(server.handleMessage(
        "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"textDocument/completion\",\"params\":{"
        "\"textDocument\":{\"uri\":" + JsonValue(appUri).serialize() + "},\"position\":{\"line\":2,\"character\":26}}}"));
    bool sawImported = false;
    for (const auto& item : compResp["result"].asArray()) {
        if (item["label"].asString() == "imported_mul") sawImported = true;
    }
    CHECK(sawImported);

    // 2. workspace/symbol finds imported_mul by query
    auto wsSymResp = JsonValue::parse(server.handleMessage(
        R"({"jsonrpc":"2.0","id":11,"method":"workspace/symbol","params":{"query":"imported"}})"));
    CHECK(wsSymResp["result"].isArray());
    bool foundWsSym = false;
    for (const auto& sym : wsSymResp["result"].asArray()) {
        if (sym["name"].asString() == "imported_mul") foundWsSym = true;
    }
    CHECK(foundWsSym);

    // 3. Cross-file references & rename span both math_mod.sph and main_mod.sph
    auto refsResp = JsonValue::parse(server.handleMessage(
        "{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"textDocument/references\",\"params\":{"
        "\"textDocument\":{\"uri\":" + JsonValue(appUri).serialize() + "},\"position\":{\"line\":2,\"character\":27}}}"));
    CHECK(refsResp["result"].isArray());
    CHECK(refsResp["result"].asArray().size() >= 2u);

    auto renResp = JsonValue::parse(server.handleMessage(
        "{\"jsonrpc\":\"2.0\",\"id\":13,\"method\":\"textDocument/rename\",\"params\":{"
        "\"textDocument\":{\"uri\":" + JsonValue(appUri).serialize() +
        "},\"position\":{\"line\":2,\"character\":27},\"newName\":\"renamed_mul\"}}"));
    CHECK(renResp["result"]["changes"].isObject());
    CHECK_EQ(renResp["result"]["changes"].asObject().size(), size_t(2));

    // 4. Cross-file hover on imported_mul resolves signature from math_mod.sph
    auto hovResp = JsonValue::parse(server.handleMessage(
        "{\"jsonrpc\":\"2.0\",\"id\":14,\"method\":\"textDocument/hover\",\"params\":{"
        "\"textDocument\":{\"uri\":" + JsonValue(appUri).serialize() + "},\"position\":{\"line\":2,\"character\":27}}}"));
    CHECK(hovResp["result"]["contents"]["value"].isString());
    std::string hovMd = hovResp["result"]["contents"]["value"].asString();
    CHECK(hovMd.find("imported_mul") != std::string::npos);
    CHECK(hovMd.find("i64") != std::string::npos);

    std::filesystem::remove_all(wsDir, ec);
}

TEST_CASE("LSP v0.3.3: publishDiagnostics includes structured E0xxx error codes") {
    LspServer server;
    std::ostringstream out;
    std::string badDoc = "<?php\nfn main(): i32 {\n    let x: i32 = \"oops\";\n    return 0;\n}\n";
    server.handleMessage(
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{"
        "\"textDocument\":{\"uri\":\"file:///diag_code_v033.sph\",\"languageId\":\"sph\",\"version\":1,"
        "\"text\":" + JsonValue(badDoc).serialize() + "}}}", &out);
    std::string published = out.str();
    CHECK(published.find("publishDiagnostics") != std::string::npos);
    CHECK(published.find("\"code\":\"E0") != std::string::npos);
}

} // namespace sph::lsp

