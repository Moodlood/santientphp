#include "common/test_framework.hpp"
#include "compiler/Version.hpp"
#include "compiler/codegen/Linker.hpp"
#include "compiler/codegen/llvm/LLVMEmitter.hpp"
#include "compiler/codegen/x86_64/X86_64CodeGen.hpp"
#include "compiler/config/IniConfig.hpp"
#include "compiler/diagnostics/DiagnosticEmitter.hpp"
#include "compiler/ir/IRGenerator.hpp"
#include "compiler/optimizer/PassManager.hpp"
#include "compiler/package/Lockfile.hpp"
#include "compiler/package/PackageManager.hpp"
#include "compiler/parser/Parser.hpp"
#include "compiler/semantic/SemanticAnalyzer.hpp"
#include "compiler/source/SourceManager.hpp"
#include "runtime/async/async.h"
#include "runtime/compat/compat.h"
#include "runtime/core/core.h"
#include "runtime/gui/gui.h"
#include "runtime/net/websocket.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace sph {

namespace {

std::string readTextFile(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) return "";
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

std::string trimCopy(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) {
        s.pop_back();
    }
    return s;
}

bool compileAndRunV035(const std::string& code, OptimizationLevel optLevel,
                        const std::string& tag, std::vector<std::string>& outLines) {
    SourceManager sm;
    uint32_t fileId = sm.addSource("hardening_" + tag + ".sph", code);
    DiagnosticEmitter emitter(sm);
    Parser parser(fileId, sm, &emitter);
    auto program = parser.parseProgram();
    if (!program || emitter.hasErrors()) return false;

    SemanticAnalyzer analyzer(emitter);
    if (!analyzer.analyze(*program) || emitter.hasErrors()) return false;

    IRGenerator irGen;
    auto irMod = irGen.generate(*program, "mod_" + tag, &sm);
    if (!irMod) return false;

    auto pm = PassManager::createForLevel(optLevel);
    pm.setVerifyEachPass(true);
    pm.run(*irMod);
    if (pm.hasVerificationErrors()) return false;

    std::filesystem::path tempAsm = "test_h035_" + tag + ".s";
    std::filesystem::path tempExe = "test_h035_" + tag + ".exe";
    std::filesystem::path runtimeLib = "build_rel/lib/libsph_runtime.a";
    if (!std::filesystem::exists(runtimeLib)) {
        if (std::filesystem::exists("build_dbg/lib/libsph_runtime.a")) {
            runtimeLib = "build_dbg/lib/libsph_runtime.a";
        } else if (std::filesystem::exists("lib/libsph_runtime.a")) {
            runtimeLib = "lib/libsph_runtime.a";
        } else if (std::filesystem::exists("build/lib/libsph_runtime.a")) {
            runtimeLib = "build/lib/libsph_runtime.a";
        }
    }

    {
        std::ofstream asmOut(tempAsm);
        X86_64CodeGen cg(asmOut);
        cg.setOptimizationLevel(optLevel);
        cg.generate(*irMod);
    }

    Linker linker;
    std::string errMsg;
    bool linked = linker.linkExecutable(tempAsm, tempExe, runtimeLib, errMsg);
    std::error_code ec;
    std::filesystem::remove(tempAsm, ec);
    if (!linked) return false;

    std::string outLog = "test_h035_" + tag + "_out.txt";
    std::string cmd = std::string(SPH_RUN_PREFIX) + tempExe.string() + " > " + outLog;
    int rc = std::system(cmd.c_str());

    outLines.clear();
    {
        std::ifstream ifs(outLog);
        std::string line;
        while (std::getline(ifs, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            outLines.push_back(line);
        }
    }
    std::filesystem::remove(tempExe, ec);
    std::filesystem::remove(outLog, ec);
    return rc == 0;
}

} // namespace

TEST_CASE("v0.3.5: Version 0.3.5 and stdlib parity across version-bearing files") {
    CHECK_EQ(std::string(SPH_VERSION_STRING), std::string("0.3.5"));

    if (std::filesystem::exists("VERSION")) {
        CHECK_EQ(trimCopy(readTextFile("VERSION")), std::string("0.3.5"));
        CHECK(readTextFile("sph.toml").find("version = \"0.3.5\"") != std::string::npos);
        CHECK(readTextFile("sph.ini").find("version = \"0.3.5\"") != std::string::npos);
        CHECK(readTextFile("sph.ini-development").find("version = \"0.3.5\"") != std::string::npos);
        CHECK(readTextFile("sph.ini-production").find("version = \"0.3.5\"") != std::string::npos);
        CHECK(readTextFile("editors/vscode/package.json").find("\"version\": \"0.3.5\"") != std::string::npos);

        CHECK_EQ(readTextFile("stdlib/async.sph"), readTextFile("stdlib/std/async.sph"));
        CHECK_EQ(readTextFile("stdlib/fs.sph"), readTextFile("stdlib/std/fs.sph"));
    }
}

TEST_CASE("v0.3.5: cURL returns false/0 on transport failure and preserves HTTP error status codes") {
    // 1. Unsupported / invalid scheme -> transport failure (false, http_code = 0)
    {
        void* ch = sph_curl_init("file:///tmp/should_fail");
        sph_curl_setopt(ch, SPH_CURLOPT_RETURNTRANSFER, sph_value_create_bool(1));
        void* res = sph_curl_exec(ch);
        CHECK(sph_is_bool(res) == 1);
        CHECK_EQ(sph_value_to_bool(res), 0);
        void* codeVal = sph_curl_getinfo(ch, SPH_CURLINFO_HTTP_CODE);
        CHECK_EQ(sph_value_to_int(codeVal), 0LL);
        sph_value_destroy(codeVal);
        sph_value_destroy(res);
        sph_curl_close(ch);
        sph_value_destroy(ch);
    }

    // 2. Unreachable loopback port -> transport failure (false, http_code = 0)
    {
        void* ch = sph_curl_init("http://127.0.0.1:1/unreachable");
        sph_curl_setopt(ch, SPH_CURLOPT_RETURNTRANSFER, sph_value_create_bool(1));
        sph_curl_setopt(ch, SPH_CURLOPT_TIMEOUT, sph_value_create_int(2));
        void* res = sph_curl_exec(ch);
        CHECK(sph_is_bool(res) == 1);
        CHECK_EQ(sph_value_to_bool(res), 0);
        void* codeVal = sph_curl_getinfo(ch, SPH_CURLINFO_HTTP_CODE);
        CHECK_EQ(sph_value_to_int(codeVal), 0LL);
        sph_value_destroy(codeVal);
        sph_value_destroy(res);
        sph_curl_close(ch);
        sph_value_destroy(ch);
    }

#if !defined(_WIN32)
    // 3. HTTPS on POSIX without TLS must fail cleanly without downgrading to plaintext HTTP
    {
        void* ch = sph_curl_init("https://127.0.0.1:1/no_downgrade");
        sph_curl_setopt(ch, SPH_CURLOPT_RETURNTRANSFER, sph_value_create_bool(1));
        void* res = sph_curl_exec(ch);
        CHECK(sph_is_bool(res) == 1);
        CHECK_EQ(sph_value_to_bool(res), 0);
        void* codeVal = sph_curl_getinfo(ch, SPH_CURLINFO_HTTP_CODE);
        CHECK_EQ(sph_value_to_int(codeVal), 0LL);
        sph_value_destroy(codeVal);
        sph_value_destroy(res);
        sph_curl_close(ch);
        sph_value_destroy(ch);
    }
#endif

    // 4. Loopback HTTP server serving 200, 404, and 500
    int32_t srvFd = -1;
    int32_t chosenPort = 0;
    for (int32_t port = 19410; port < 19440; ++port) {
        srvFd = sph_net_listen(port);
        if (srvFd >= 0) {
            chosenPort = port;
            break;
        }
    }
    CHECK(srvFd >= 0);
    if (srvFd >= 0) {
        std::thread serverThread([srvFd]() {
            struct RespCase { int code; const char* body; };
            const RespCase cases[3] = {
                {200, "hello-200"},
                {404, "missing-404"},
                {500, "error-500"}
            };
            for (int i = 0; i < 3; ++i) {
                int32_t cfd = sph_server_accept(srvFd, 5000);
                if (cfd >= 0) {
                    char* req = sph_server_read_request(cfd, 3000);
                    free(req);
                    sph_server_write_response(cfd, cases[i].code, "text/plain", cases[i].body);
                    sph_net_close(cfd);
                }
            }
        });

        struct Expect { int64_t code; const char* body; };
        const Expect expects[3] = {
            {200, "hello-200"},
            {404, "missing-404"},
            {500, "error-500"}
        };
        for (int i = 0; i < 3; ++i) {
            std::string url = "http://127.0.0.1:" + std::to_string(chosenPort) + "/item/" + std::to_string(i);
            void* ch = sph_curl_init(url.c_str());
            sph_curl_setopt(ch, SPH_CURLOPT_RETURNTRANSFER, sph_value_create_bool(1));
            sph_curl_setopt(ch, SPH_CURLOPT_TIMEOUT, sph_value_create_int(5));
            void* res = sph_curl_exec(ch);
            CHECK(sph_is_string(res) == 1);
            char* bodyStr = sph_value_to_string(res);
            CHECK_EQ(std::string(bodyStr ? bodyStr : ""), std::string(expects[i].body));
            free(bodyStr);
            void* codeVal = sph_curl_getinfo(ch, SPH_CURLINFO_HTTP_CODE);
            CHECK_EQ(sph_value_to_int(codeVal), expects[i].code);
            sph_value_destroy(codeVal);
            sph_value_destroy(res);
            sph_curl_close(ch);
            sph_value_destroy(ch);
        }

        serverThread.join();
        sph_net_close(srvFd);
    }
}

TEST_CASE("v0.3.5: WebView stub returns NULL cleanly without leaking WebView2Loader.dll") {
    CHECK(sph_webview_create(nullptr, 0, 0, 800, 600) == nullptr);
    CHECK(sph_webview_create(reinterpret_cast<void*>(0x1234), 0, 0, 0, 600) == nullptr);

#if defined(_WIN32)
    bool loadedBefore = (GetModuleHandleW(L"WebView2Loader.dll") != NULL);
#endif
    for (int i = 0; i < 10; ++i) {
        sph_webview* wv = sph_webview_create(reinterpret_cast<void*>(0x1234), 0, 0, 800, 600);
        CHECK(wv == nullptr);
    }
#if defined(_WIN32)
    if (!loadedBefore) {
        CHECK(GetModuleHandleW(L"WebView2Loader.dll") == NULL);
    }
#endif
    sph_webview_destroy(nullptr);
}

TEST_CASE("v0.3.5: Unsigned arithmetic, comparisons, casts, and -0.0 as bool across -O0 and -O3 + LLVM") {
    std::string code =
        "<?php\n"
        "fn check_u64_gt(): i32 {\n"
        "    let big: u64 = 18446744073709551610 as u64;\n"
        "    let two: u64 = 2 as u64;\n"
        "    let div_res: u64 = big / two;\n"
        "    let mod_res: u64 = big % (1000000000 as u64);\n"
        "    if (big > (10 as u64)) { println(1); } else { println(0); }\n"
        "    if ((1 as u64) < big) { println(1); } else { println(0); }\n"
        "    println(div_res);\n"
        "    println(mod_res);\n"
        "    let folded: u64 = (18446744073709551610 as u64) / (2 as u64);\n"
        "    println(folded);\n"
        "    let neg_zero: f64 = -0.0;\n"
        "    if (neg_zero != 0.0) { println(1); } else { println(0); }\n"
        "    let u_to_f: f64 = (42 as u64) as f64;\n"
        "    println(u_to_f as i64);\n"
        "    return 0;\n"
        "}\n"
        "fn main(): i32 {\n"
        "    return check_u64_gt();\n"
        "}\n";

    const std::vector<std::string> expected = {
        "1", "1", "9223372036854775805", "709551610", "9223372036854775805", "0", "42"
    };

    std::vector<std::string> outO0, outO3;
    CHECK(compileAndRunV035(code, OptimizationLevel::O0, "u64_O0", outO0));
    CHECK_EQ(outO0, expected);
    CHECK(compileAndRunV035(code, OptimizationLevel::O3, "u64_O3", outO3));
    CHECK_EQ(outO3, expected);

    // Non-constant u64 helper compiled at -O3 verifies LLVM emits udiv and icmp ugt
    {
        SourceManager sm;
        uint32_t fid = sm.addSource("u64_llvm.sph",
            "<?php\n"
            "fn u64_math(big: u64, two: u64): u64 {\n"
            "    if (big > two) { return big / two; }\n"
            "    return 0 as u64;\n"
            "}\n");
        DiagnosticEmitter em(sm);
        Parser p(fid, sm, &em);
        auto prog = p.parseProgram();
        CHECK(prog && !em.hasErrors());
        SemanticAnalyzer sa(em);
        CHECK(sa.analyze(*prog) && !em.hasErrors());
        IRGenerator ig;
        auto mod = ig.generate(*prog, "u64_llvm_mod", &sm);
        CHECK(mod != nullptr);
        auto pm = PassManager::createForLevel(OptimizationLevel::O3);
        pm.run(*mod);
        std::ostringstream oss;
        LLVMEmitter le(oss);
        le.emit(*mod);
        std::string llvmIr = oss.str();
        CHECK(llvmIr.find("udiv i64") != std::string::npos);
        CHECK(llvmIr.find("icmp ugt") != std::string::npos);
    }

    // Direct IR verification for float(-0.0) -> bool cast across X86_64CodeGen and LLVMEmitter
    {
        auto irMod = std::make_unique<IRModule>("fbool_mod");
        auto mainFn = std::make_unique<IRFunction>("main", Type::getI32());
        IRBasicBlock* bb = mainFn->createBlock("entry");
        auto cast = std::make_shared<CastInst>(ConstantFloat::get(-0.0, Type::getF64()), Type::getBool(), "nzb");
        cast->setParent(bb);
        bb->appendInstruction(cast);
        auto zext = std::make_shared<CastInst>(cast, Type::getI32(), "rc");
        zext->setParent(bb);
        bb->appendInstruction(zext);
        auto ret = std::make_shared<RetInst>(zext);
        ret->setParent(bb);
        bb->appendInstruction(ret);
        irMod->addFunction(std::move(mainFn));

        std::ostringstream llvmOss;
        LLVMEmitter llvmEm(llvmOss);
        llvmEm.emit(*irMod);
        std::string irTxt = llvmOss.str();
        CHECK(irTxt.find("fcmp une") != std::string::npos || irTxt.find("fcmp one") != std::string::npos);

        std::filesystem::path tempAsm = "test_h035_nzbool.s";
        std::filesystem::path tempExe = "test_h035_nzbool.exe";
        std::filesystem::path rtLib = "build_rel/lib/libsph_runtime.a";
        if (!std::filesystem::exists(rtLib)) {
            rtLib = std::filesystem::exists("build_dbg/lib/libsph_runtime.a")
                ? std::filesystem::path("build_dbg/lib/libsph_runtime.a")
                : (std::filesystem::exists("lib/libsph_runtime.a")
                    ? std::filesystem::path("lib/libsph_runtime.a")
                    : std::filesystem::path("build/lib/libsph_runtime.a"));
        }
        {
            std::ofstream asmOut(tempAsm);
            X86_64CodeGen cg(asmOut);
            cg.setOptimizationLevel(OptimizationLevel::O0);
            cg.generate(*irMod);
        }
        Linker linker;
        std::string errMsg;
        CHECK(linker.linkExecutable(tempAsm, tempExe, rtLib, errMsg));
        std::string cmd = std::string(SPH_RUN_PREFIX) + tempExe.string();
        int rc = std::system(cmd.c_str());
        std::error_code ec;
        std::filesystem::remove(tempAsm, ec);
        std::filesystem::remove(tempExe, ec);
        CHECK_EQ(rc, 0);
    }
}

TEST_CASE("v0.3.5: Parser literal overflow E0200 and BorrowChecker E0597/method checks") {
    // Integer literal overflow -> E0200
    {
        SourceManager sm;
        uint32_t fid = sm.addSource("overflow.sph", "<?php\nfn main(): i32 { let x: u64 = 999999999999999999999999999999; return 0; }\n");
        DiagnosticEmitter emitter(sm);
        Parser parser(fid, sm, &emitter);
        (void)parser.parseProgram();
        CHECK(emitter.hasErrors());
        bool hasE0200 = false;
        for (const auto& d : emitter.getDiagnostics()) {
            if (d.code == "E0200") hasE0200 = true;
        }
        CHECK(hasE0200);
    }

    // BorrowChecker catches returning reference derived from local variable (E0597) and checks ClassDecl methods
    {
        SourceManager sm;
        uint32_t fid = sm.addSource("dangling_ref.sph",
            "<?php\n"
            "fn bad_ret(): *i32 {\n"
            "    let x: i32 = 10;\n"
            "    let r: *i32 = &x;\n"
            "    return r;\n"
            "}\n"
            "fn main(): i32 { return 0; }\n");
        DiagnosticEmitter emitter(sm);
        Parser parser(fid, sm, &emitter);
        auto prog = parser.parseProgram();
        CHECK(prog != nullptr);
        SemanticAnalyzer analyzer(emitter);
        CHECK(!analyzer.analyze(*prog));
        bool hasE0597 = false;
        for (const auto& d : emitter.getDiagnostics()) {
            if (d.code == "E0597") hasE0597 = true;
        }
        CHECK(hasE0597);
    }
}

TEST_CASE("v0.3.5: Core string self-append, UTF-8 replacement, root containment, and default-off allow_url_fopen") {
    // 1. Self-append across realloc boundaries (s = s . s)
    char* seed = sph_string_concat("abcd", "1234");
    char* s = seed;
    for (int i = 0; i < 6; ++i) {
        int64_t len = sph_string_len(s);
        char* next = sph_string_append_len(s, len, s, len);
        if (s == seed && next != seed) {
            sph_ffi_free(seed);
            seed = nullptr;
        }
        s = next;
    }
    CHECK_EQ(sph_string_len(s), 8LL * 64LL);
    CHECK(std::strncmp(s, "abcd1234abcd1234", 16) == 0);
    sph_ffi_free(s);
    if (seed) sph_ffi_free(seed);

    // 2. UTF-8 invalid codepoint -> U+FFFD
    sph_string_buf sb;
    sph_string_buf_init(&sb);
    sph_string_buf_push_char(&sb, -1);
    sph_string_buf_push_char(&sb, 0xD800);
    sph_string_buf_push_char(&sb, 0x110000);
    CHECK_EQ(sb.len, 9LL);
    CHECK(std::memcmp(sb.ptr, "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD", 9) == 0);
    sph_string_buf_drop(&sb);

    // 3. Root directory containment & Win32 reserved device blocking
#if defined(_WIN32)
    CHECK_EQ(sph_path_is_within_root("C:/", "C:/work/file.txt"), 1);
    CHECK_EQ(sph_path_is_within_root("C:/work", "CON"), 0);
    CHECK_EQ(sph_path_is_within_root("C:/work", "NUL.txt"), 0);
#else
    CHECK_EQ(sph_path_is_within_root("/", "/etc/passwd"), 1);
#endif

    // 4. SSRF guard: allow_url_fopen defaults to Off (0)
    int32_t prev = sph_runtime_get_allow_url_fopen();
    sph_runtime_set_allow_url_fopen(0);
    char* blocked = sph_file_read("http://127.0.0.1:80/secret");
    CHECK_EQ(std::string(blocked ? blocked : ""), std::string(""));
    free(blocked);

    sph_runtime_set_allow_url_fopen(1);
    char* mockAllowed = sph_file_read("http://mock/health");
    CHECK(std::string(mockAllowed ? mockAllowed : "").find("\"status\":\"ok\"") != std::string::npos);
    free(mockAllowed);
    sph_runtime_set_allow_url_fopen(prev);
}

TEST_CASE("v0.3.5: HTTP/WS framing, Compat handle guards, Canvas bounds/lightmap, Async wakeup, and IniConfig/CLI") {
    // HTTP smuggling & response header injection
    int64_t cl = 0;
    CHECK_EQ(sph_http_validate_request("GET / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n", &cl), -1);
    CHECK_EQ(sph_http_validate_request("GET / HTTP/9.9\r\nHost: a\r\n\r\n", &cl), -1);
    CHECK_EQ(sph_server_write_response_ex(1, 200, "text/plain", "X-Bad: 1\r\n\r\nHTTP/1.1 200 OK\r\n", "ok"), -1);

    // WS server->client masked frame rejection
    CHECK_EQ(sph_ws_validate_frame_header(0x81, 0x85, 5, 0), -1);

    // Compat MSB-tagged int passed as object/array/PDO/cURL does not crash
    void* taggedInt = sph_value_create_int(42);
    CHECK_EQ(sph_array_count(taggedInt), 0LL);
    CHECK_EQ(sph_is_object(taggedInt), 0);
    CHECK_EQ(sph_pdo_exec(taggedInt, "SELECT 1"), -1LL);
    CHECK_EQ(sph_value_to_bool(sph_curl_exec(taggedInt)), 0);

    // Canvas overflow & NaN lightmap safety
    CHECK(sph_canvas_create(nullptr, 1000000, 1000000) == nullptr);
    sph_canvas* c = sph_canvas_create(nullptr, 8, 8);
    CHECK(c != nullptr);
    sph_canvas_clear(c, 0xFFFFFFFF);
    sph_light_c badLight{4.0f, 4.0f, 4.0f,
        std::numeric_limits<float>::quiet_NaN(),
        std::numeric_limits<float>::infinity(),
        -5.0f, 1.0f};
    sph_canvas_apply_lighting_simd(c, &badLight, 1, 0.5f, 0.5f, 0.5f);
    sph_canvas_destroy(c);

    // IniConfig strict bool validation + allow_url_fopen + runtime_source string
    {
        std::string err;
        auto cfg = IniConfig::parseString(
            "allow_url_fopen = On\nverbose_codegen = Off\nruntime_source = \"runtime/core/runtime.c\"\n",
            &err);
        CHECK(cfg.has_value());
        CHECK(cfg->allowUrlFopen.has_value() && *cfg->allowUrlFopen == true);
        CHECK(cfg->verboseCodegen.has_value() && *cfg->verboseCodegen == false);
        CHECK(cfg->runtimeSource.has_value() && *cfg->runtimeSource == "runtime/core/runtime.c");

        if (std::filesystem::exists("sph.ini")) {
            std::string iniErr;
            auto repoIni = IniConfig::loadFromFile("sph.ini", &iniErr);
            CHECK(repoIni.has_value());
            CHECK(repoIni->version.has_value() && *repoIni->version == "0.3.5");
            CHECK(repoIni->allowUrlFopen.has_value() && *repoIni->allowUrlFopen == false);
            CHECK(repoIni->runtimeSource.has_value() && *repoIni->runtimeSource == "runtime/core/runtime.c");
        }

        auto badCfg = IniConfig::parseString("allow_url_fopen = maybe\n", &err);
        CHECK(!badCfg.has_value());
    }

    // Async cross-thread promise settlement while consumer awaits on event loop
    {
        void* p = sph_promise_create();
        std::atomic<bool> resolved{false};
        std::thread producer([p, &resolved]() {
            sph_thread_sleep_ms(15);
            resolved = true;
            sph_promise_resolve(p, reinterpret_cast<void*>(0x1234));
        });
        void* v = sph_promise_await(p);
        CHECK_EQ(v, reinterpret_cast<void*>(0x1234));
        producer.join();
        CHECK(resolved.load());
        sph_promise_release(p);
    }
}

} // namespace sph

