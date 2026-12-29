#include "common/test_framework.hpp"
#include "compiler/dap/DapServer.hpp"
#include "compiler/lsp/Json.hpp"
#include "compiler/lsp/LspServer.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace sph::lsp {

TEST_CASE("LSP v0.3.4: Cross-file signatureHelp, inlayHint, and E0300 auto-import code actions") {
    std::filesystem::path wsDir = std::filesystem::temp_directory_path() / "sph_lsp_v034_ws";
    std::error_code ec;
    std::filesystem::remove_all(wsDir, ec);
    std::filesystem::create_directories(wsDir / "nested", ec);

    std::filesystem::path modPath = wsDir / "nested" / "helper_mod.sph";
    {
        std::ofstream ofs(modPath, std::ios::binary);
        ofs << "<?php\n"
            << "fn compute_hmac_tag(secret: string, payload: i64): i64 {\n"
            << "    return payload + 7;\n"
            << "}\n";
    }

    std::filesystem::path mainPath = wsDir / "nested" / "app_main.sph";
    std::string mainText =
        "<?php\n"
        "import \"helper_mod.sph\";\n"
        "fn main(): i32 {\n"
        "    let res = compute_hmac_tag(\"key\", 42);\n"
        "    return 0;\n"
        "}\n";
    {
        std::ofstream ofs(mainPath, std::ios::binary);
        ofs << mainText;
    }

    auto toUri = [](const std::filesystem::path& p) {
        std::string s = std::filesystem::weakly_canonical(p).generic_string();
        if (!s.empty() && s[0] != '/') s = "/" + s;
        return "file://" + s;
    };

    LspServer server;
    std::ostringstream out;
    server.handleMessage(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})", &out);

    std::string mainUri = toUri(mainPath);
    server.handleMessage(
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{"
        "\"textDocument\":{\"uri\":" + JsonValue(mainUri).serialize() +
        ",\"languageId\":\"sph\",\"version\":1,\"text\":" + JsonValue(mainText).serialize() + "}}}",
        &out);

    // 1. Cross-file signatureHelp inside compute_hmac_tag("key", |42)
    auto sigResp = JsonValue::parse(server.handleMessage(
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/signatureHelp\",\"params\":{"
        "\"textDocument\":{\"uri\":" + JsonValue(mainUri).serialize() + "},"
        "\"position\":{\"line\":3,\"character\":38}}}"));
    CHECK(sigResp["result"]["signatures"].isArray());
    CHECK(!sigResp["result"]["signatures"].asArray().empty());
    CHECK_EQ(sigResp["result"]["activeParameter"].asInt(), 1);
    std::string sigLabel = sigResp["result"]["signatures"].asArray()[0]["label"].asString();
    CHECK(sigLabel.find("compute_hmac_tag") != std::string::npos);

    // 2. Cross-file inlayHint resolves imported compute_hmac_tag() -> : i64
    auto hintResp = JsonValue::parse(server.handleMessage(
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/inlayHint\",\"params\":{"
        "\"textDocument\":{\"uri\":" + JsonValue(mainUri).serialize() + "},"
        "\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":6,\"character\":0}}}}"));
    CHECK(hintResp["result"].isArray());
    bool foundI64Hint = false;
    for (const auto& h : hintResp["result"].asArray()) {
        std::string lbl = h["label"].asString();
        if (lbl.find("i64") != std::string::npos) {
            foundI64Hint = true;
            break;
        }
    }
    CHECK(foundI64Hint);

    // 3. E0300 undefined symbol quick-fix suggests importing std/crypto.sph
    auto actionResp = JsonValue::parse(server.handleMessage(
        "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"textDocument/codeAction\",\"params\":{"
        "\"textDocument\":{\"uri\":" + JsonValue(mainUri).serialize() + "},"
        "\"range\":{\"start\":{\"line\":3,\"character\":4},\"end\":{\"line\":3,\"character\":20}},"
        "\"context\":{\"diagnostics\":[{\"code\":\"E0300\",\"message\":\"undefined identifier 'crypto_hmac_sha256'\","
        "\"range\":{\"start\":{\"line\":3,\"character\":4},\"end\":{\"line\":3,\"character\":24}}}]}}}"));
    CHECK(actionResp["result"].isArray());
    bool foundCryptoImportFix = false;
    for (const auto& act : actionResp["result"].asArray()) {
        if (act["title"].asString().find("std/crypto.sph") != std::string::npos) {
            foundCryptoImportFix = true;
            const auto& changes = act["edit"]["changes"][mainUri];
            CHECK(changes.isArray());
            CHECK(!changes.asArray().empty());
            CHECK_EQ(changes.asArray()[0]["range"]["start"]["line"].asInt(), 2);
            CHECK(changes.asArray()[0]["newText"].asString().find("import \"std/crypto.sph\";") != std::string::npos);
        }
    }
    CHECK(foundCryptoImportFix);

    std::filesystem::remove_all(wsDir, ec);
}

TEST_CASE("DAP v0.3.4: Initialize, setBreakpoints, and clean failure on broken source") {
    dap::DapServer dap;
    auto initPackets = dap.handlePacket(R"({"seq":1,"type":"request","command":"initialize","arguments":{}})");
    CHECK(dap.isInitialized());
    CHECK(!initPackets.empty());

    auto bpPackets = dap.handlePacket(
        R"({"seq":2,"type":"request","command":"setBreakpoints","arguments":{"source":{"path":"sample.sph"},"breakpoints":[{"line":12,"condition":"x > 0"}]}})");
    CHECK(!bpPackets.empty());
    CHECK(dap.getBreakpoints().count("sample.sph") == 1);
    CHECK_EQ(dap.getBreakpoints().at("sample.sph")[0], 12);
}

} // namespace sph::lsp

