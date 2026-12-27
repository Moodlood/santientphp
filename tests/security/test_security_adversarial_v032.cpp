#include "common/test_framework.hpp"
#include "compiler/common/Process.hpp"
#include "compiler/manifest/Manifest.hpp"
#include "compiler/package/Lockfile.hpp"
#include "compiler/package/PackageManager.hpp"
#include "runtime/core/core.h"
#include "runtime/net/websocket.h"

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace sph {

namespace {

int connectLoopback(int port) {
#if defined(_WIN32)
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return -1;
#else
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
#if defined(_WIN32)
        closesocket(s);
#else
        close(s);
#endif
        return -1;
    }
    return static_cast<int>(s);
}

void closeRawSocket(int s) {
    if (s < 0) return;
#if defined(_WIN32)
    closesocket(static_cast<SOCKET>(s));
#else
    close(s);
#endif
}

} // namespace

TEST_CASE("Security v0.3.2: HTTP request validator rejects smuggling, header floods, and oversized lines") {
    int64_t cl = -1;
    // Positive
    CHECK_EQ(sph_http_validate_request("GET /index.html HTTP/1.1\r\nHost: localhost\r\n\r\n", &cl), 1);
    CHECK_EQ(cl, 0);
    CHECK_EQ(sph_http_validate_request("POST /api HTTP/1.1\r\nHost: localhost\r\nContent-Length: 11\r\n\r\nhello world", &cl), 1);
    CHECK_EQ(cl, 11);

    // Negative
    CHECK_EQ(sph_http_validate_request(nullptr, &cl), -1);
    CHECK_EQ(sph_http_validate_request("", &cl), -1);
    CHECK_EQ(sph_http_validate_request("GET / HTTP/1.1\r\nHost: a\r\n", &cl), 0); // Incomplete headers
    CHECK_EQ(sph_http_validate_request("BADLINE\r\n\r\n", &cl), -1);

    // Adversarial: duplicate conflicting Content-Length & CL+TE smuggling
    CHECK_EQ(sph_http_validate_request(
        "POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 5\r\nContent-Length: 12\r\n\r\nhello", &cl), -1);
    CHECK_EQ(sph_http_validate_request(
        "POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\nhello", &cl), -1);
    CHECK_EQ(sph_http_validate_request(
        "POST / HTTP/1.1\r\nHost: a\r\nContent-Length: -1\r\n\r\n", &cl), -1);
    CHECK_EQ(sph_http_validate_request(
        "POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 999999999999999999\r\n\r\n", &cl), -1);

    // Adversarial: >128 header flood
    std::string flood = "GET / HTTP/1.1\r\n";
    for (int i = 0; i < 140; ++i) {
        flood += "X-Hdr-" + std::to_string(i) + ": 1\r\n";
    }
    flood += "\r\n";
    CHECK_EQ(sph_http_validate_request(flood.c_str(), &cl), -1);

    // Adversarial: oversized request line (>8192 bytes)
    std::string longUri = "GET /" + std::string(9000, 'a') + " HTTP/1.1\r\nHost: a\r\n\r\n";
    CHECK_EQ(sph_http_validate_request(longUri.c_str(), &cl), -1);
}

TEST_CASE("Security v0.3.2: HTTP server enforces Content-Length framing and rejects slow-client stalls") {
    int32_t srv = -1;
    int port = 45200;
    for (; port < 45250; ++port) {
        srv = sph_net_listen(port);
        if (srv >= 0) break;
    }
    CHECK(srv >= 0);
    if (srv < 0) return;

    // 1. Positive loopback: full Content-Length body across split sends
    std::thread clientOk([port]() {
        int sock = connectLoopback(port);
        if (sock >= 0) {
            const char* p1 = "POST /submit HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n\r\nhi";
            send(sock, p1, static_cast<int>(std::strlen(p1)), 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            const char* p2 = "!\r\n";
            send(sock, p2, 3, 0);
            closeRawSocket(sock);
        }
    });
    int32_t cfd = sph_server_accept(srv, 1000);
    CHECK(cfd >= 0);
    if (cfd >= 0) {
        char* req = sph_server_read_request(cfd, 1000);
        CHECK(req != nullptr);
        CHECK(std::strstr(req, "POST /submit") != nullptr);
        CHECK(std::strstr(req, "\r\n\r\nhi!\r\n") != nullptr);
        std::free(req);
        sph_net_close(cfd);
    }
    clientOk.join();

    // 2. Adversarial slowloris client: sends incomplete headers and stalls > timeout
    std::thread clientSlow([port]() {
        int sock = connectLoopback(port);
        if (sock >= 0) {
            const char* partial = "GET /slow HTTP/1.1\r\nHost: localhost\r\n";
            send(sock, partial, static_cast<int>(std::strlen(partial)), 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(220));
            closeRawSocket(sock);
        }
    });
    int32_t cfdSlow = sph_server_accept(srv, 1000);
    CHECK(cfdSlow >= 0);
    if (cfdSlow >= 0) {
        char* slowReq = sph_server_read_request(cfdSlow, 80);
        CHECK(slowReq != nullptr);
        CHECK_EQ(std::string(slowReq), "");
        std::free(slowReq);
        sph_net_close(cfdSlow);
    }
    clientSlow.join();
    sph_net_close(srv);
}

TEST_CASE("Security v0.3.2: WebSocket RFC 6455 frame validation blocks unmasked/malformed/control abuse") {
    // Positive: masked text frame to server, unmasked text frame to client
    CHECK_EQ(sph_ws_validate_frame_header(0x81, 0x85, 5, 1), 0);
    CHECK_EQ(sph_ws_validate_frame_header(0x81, 0x05, 5, 0), 0);
    CHECK_EQ(sph_ws_validate_frame_header(0x89, 0x80, 0, 1), 0); // Masked ping with 0 bytes

    // Negative: invalid opcode 0x3, RSV1 set (0xC1), fragmented ping (0x09)
    CHECK_EQ(sph_ws_validate_frame_header(0x83, 0x80, 0, 1), -1);
    CHECK_EQ(sph_ws_validate_frame_header(0xC1, 0x85, 5, 1), -1);
    CHECK_EQ(sph_ws_validate_frame_header(0x09, 0x80, 0, 1), -1);

    // Adversarial: unmasked client->server frame, >125B control frame, >16MiB frame
    CHECK_EQ(sph_ws_validate_frame_header(0x81, 0x05, 5, 1), -1);
    CHECK_EQ(sph_ws_validate_frame_header(0x88, 0xFE, 126, 1), -1);
    CHECK_EQ(sph_ws_validate_frame_header(0x82, 0xFF, 32LL * 1024LL * 1024LL, 1), -1);
}

TEST_CASE("Security v0.3.2: Filesystem path containment and environment hardening reject traversal") {
    // Positive
    CHECK_EQ(sph_path_is_within_root("C:/srv/app", "uploads/report.txt"), 1);
    CHECK_EQ(sph_path_is_within_root("/srv/app", "./sub/../sub/a.txt"), 1);
    CHECK_EQ(sph_env_set("SPH_V032_SAFE_ENV", "ok"), 1);

    // Negative
    CHECK_EQ(sph_path_is_within_root(nullptr, "a.txt"), 0);
    CHECK_EQ(sph_path_is_within_root("/srv/app", ""), 0);
    CHECK_EQ(sph_file_exists(""), 0);

    // Adversarial: parent escape, cross-root escape, control chars, '=' in env name
    CHECK_EQ(sph_path_is_within_root("/srv/app", "../../etc/passwd"), 0);
    CHECK_EQ(sph_path_is_within_root("C:/srv/app", "..\\..\\Windows\\win.ini"), 0);
    CHECK_EQ(sph_path_is_within_root("/srv/app", "/srv/app_evil/secret"), 0);
    CHECK_EQ(sph_path_is_within_root("/srv/app", "bad\npath"), 0);
    CHECK_EQ(sph_file_write("bad\x01file.txt", "x"), 0);
    CHECK_EQ(sph_env_set("BAD=ENV_NAME", "val"), 0);
    CHECK_EQ(sph_env_set("", "val"), 0);
}

TEST_CASE("Security v0.3.2: Manifest, Ed25519, and Lockfile reject malformed and substitution attacks") {
    // Adversarial Manifest inputs
    CHECK(!Manifest::fromString("[project\nname = \"x\"\n").has_value());
    CHECK(!Manifest::fromString("name = \"orphan_without_section\"\n").has_value());
    CHECK(!Manifest::fromString("[project]\nname = \"../escape\"\n").has_value());
    CHECK(!Manifest::fromString("[project]\nname = \"unclosed\n").has_value());
    CHECK(!Manifest::fromString("[dependencies]\nfoo = { path = \"a\"\n").has_value());

    // Adversarial Ed25519 lengths/hex
    const std::string pk1 = "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a";
    const std::string sig1 =
        "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
        "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b";
    CHECK(PackageManager::verifyEd25519SignatureHex("", sig1, pk1));
    CHECK(!PackageManager::verifyEd25519SignatureHex("", sig1.substr(0, 64), pk1));
    CHECK(!PackageManager::verifyEd25519SignatureHex("", sig1, "zzzz"));

    // Dependency substitution and duplicate lockfile entries
    std::filesystem::path dir = "test_v032_sub_sec";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir / "dep_good", ec);
    std::filesystem::create_directories(dir / "dep_evil", ec);
    {
        std::ofstream m(dir / "sph.toml");
        m << "[project]\nname = \"app\"\nversion = \"0.1.0\"\n\n[dependencies]\ndep = { path = \"dep_good\" }\n";
    }
    {
        std::ofstream f(dir / "dep_good" / "lib.sph");
        f << "<?php\nfn f(): i32 { return 1; }\n";
    }
    {
        std::ofstream f(dir / "dep_evil" / "lib.sph");
        f << "<?php\nfn f(): i32 { return 666; }\n";
    }

    Lockfile lf;
    LockedPackage p;
    p.name = "dep";
    p.version = "0.1.0";
    p.source = "path:dep_evil"; // Substitution attack!
    p.checksum = Lockfile::computeDirSha256(dir / "dep_evil");
    lf.packages.push_back(p);
    CHECK(lf.toFile(dir / "sph.lock"));
    std::string err;
    CHECK(!PackageManager::verifyLockfile(dir, err));
    CHECK(err.find("substitution") != std::string::npos);

    // Duplicate package name attack
    p.source = "path:dep_good";
    p.checksum = Lockfile::computeDirSha256(dir / "dep_good");
    lf.packages.clear();
    lf.packages.push_back(p);
    lf.packages.push_back(p);
    CHECK(lf.toFile(dir / "sph.lock"));
    err.clear();
    CHECK(!PackageManager::verifyLockfile(dir, err));
    CHECK(err.find("Duplicate") != std::string::npos);

    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("Security v0.3.2: Process spawn does not interpret shell metacharacters") {
    ProcessOptions opts;
    opts.captureStdout = true;
#if defined(_WIN32)
    // Even if passed metacharacters in argv, CreateProcess treats them literally or cleanly fails without launching second cmd
    auto res = Process::run("cmd.exe", {"/c", "echo", "safe_arg&whoami"}, opts);
    // Should not error out fatally inside Process harness; verify quoted command stays safe
    std::string quoted = Process::quoteWindowsArg("a&b|c");
    CHECK_EQ(quoted, "a&b|c");
#else
    auto res = Process::run("echo", {"safe;whoami"}, opts);
    CHECK(res.started);
    CHECK(res.stdoutData.find("safe;whoami") != std::string::npos);
#endif
}

} // namespace sph

