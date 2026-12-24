#include "common/test_framework.hpp"
#include "compiler/codegen/Linker.hpp"
#include "compiler/common/Process.hpp"
#include "compiler/package/Lockfile.hpp"
#include "compiler/package/PackageManager.hpp"
#include "runtime/core/core.h"
#include "runtime/core/ed25519.h"
#include "runtime/core/siphash.h"
#include "runtime/net/websocket.h"
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace sph {

TEST_CASE("Security: Process argument validation blocks library and sanitizer injection") {
    CHECK(Process::isValidLibraryName("user32"));
    CHECK(Process::isValidLibraryName("stdc++"));
    CHECK(Process::isValidLibraryName("sqlite3"));
    CHECK(!Process::isValidLibraryName(""));
    CHECK(!Process::isValidLibraryName("-Wl,--export-dynamic"));
    CHECK(!Process::isValidLibraryName("foo;calc.exe"));
    CHECK(!Process::isValidLibraryName("foo bar"));

    CHECK(Process::isValidSanitizerList(""));
    CHECK(Process::isValidSanitizerList("address,undefined"));
    CHECK(Process::isValidSanitizerList("thread"));
    CHECK(!Process::isValidSanitizerList("address,"));
    CHECK(!Process::isValidSanitizerList("address;rm -rf /"));
    CHECK(!Process::isValidSanitizerList("address -Wl,bad"));

    Linker linker;
    std::string errMsg;
    CHECK(!linker.linkExecutable("a.s", "a.exe", std::vector<std::filesystem::path>{},
                                 errMsg, "", false, Target::getHostTarget(),
                                 false, "", "", {"foo;evil"}, {}));
    CHECK(errMsg.find("invalid library name") != std::string::npos);

    errMsg.clear();
    CHECK(!linker.linkExecutable("a.s", "a.exe", std::vector<std::filesystem::path>{},
                                 errMsg, "", false, Target::getHostTarget(),
                                 false, "", "", {}, {}, true, "address;whoami"));
    CHECK(errMsg.find("invalid sanitizer") != std::string::npos);
}

TEST_CASE("Security: Process::quoteWindowsArg preserves spaces, quotes, and metacharacters") {
    CHECK_EQ(Process::quoteWindowsArg("simple"), "simple");
    CHECK_EQ(Process::quoteWindowsArg(""), "\"\"");
    CHECK_EQ(Process::quoteWindowsArg("two words"), "\"two words\"");
    CHECK_EQ(Process::quoteWindowsArg("a\"b"), "\"a\\\"b\"");
    CHECK_EQ(Process::quoteWindowsArg("C:\\Program Files\\"), "\"C:\\Program Files\\\\\"");
}

TEST_CASE("Security: SipHash-2-4 matches standard test vector") {
    // Official SipHash-2-4 test vector: 15-byte message 00..0e, key 00..0f -> a129ca6149be45e5
    uint8_t key[16];
    uint8_t msg[15];
    for (int i = 0; i < 16; ++i) key[i] = static_cast<uint8_t>(i);
    for (int i = 0; i < 15; ++i) msg[i] = static_cast<uint8_t>(i);
    uint64_t digest = sph_siphash24(msg, sizeof(msg), key);
    CHECK_EQ(digest, UINT64_C(0xa129ca6149be45e5));
}

TEST_CASE("Security: RFC 8032 Ed25519 signature verification passes valid vectors and rejects tampering") {
    // RFC 8032 Section 7.1 TEST 1: empty message
    const std::string pk1 = "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a";
    const std::string sig1 =
        "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
        "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b";
    CHECK(PackageManager::verifyEd25519SignatureHex("", sig1, pk1));
    CHECK(!PackageManager::verifyEd25519SignatureHex("a", sig1, pk1));

    // RFC 8032 Section 7.1 TEST 2: 1-byte message 0x72 ('r')
    const std::string pk2 = "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c";
    const std::string sig2 =
        "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
        "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00";
    CHECK(PackageManager::verifyEd25519SignatureHex("r", sig2, pk2));
    CHECK(!PackageManager::verifyEd25519SignatureHex("s", sig2, pk2));

    // RFC 8032 Section 7.1 TEST 3: 2-byte message 0xaf 0x82
    const std::string pk3 = "fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025";
    const std::string sig3 =
        "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac"
        "18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a";
    std::string msg3;
    msg3.push_back(static_cast<char>(0xaf));
    msg3.push_back(static_cast<char>(0x82));
    CHECK(PackageManager::verifyEd25519SignatureHex(msg3, sig3, pk3));
}

TEST_CASE("Security: HTTP response writer rejects CRLF header injection and WebSocket rejects CRLF host/path") {
    CHECK_EQ(sph_server_write_response(1, 200, "text/plain\r\nX-Injected: evil", "hi"), -1);
    CHECK_EQ(sph_server_write_response_ex(1, 200, "text/plain", "Bad\x01Header\r\n", "hi"), -1);
    CHECK(sph_ws_connect("evil.com\r\nHost: attacker", 80, "/") == nullptr);
    CHECK(sph_ws_connect("127.0.0.1", 80, "/\r\nX-Evil: 1") == nullptr);
}

TEST_CASE("Security: PackageManager enforces SemVer constraints and path safety in sph.lock") {
    std::filesystem::path testDir = "test_sec_pkg_dir";
    std::error_code ec;
    std::filesystem::remove_all(testDir, ec);
    std::filesystem::create_directories(testDir / "dep", ec);

    {
        std::ofstream toml(testDir / "sph.toml");
        toml << "[project]\nname = \"sec_test\"\nversion = \"0.3.0\"\n\n"
             << "[dependencies]\ndep = { path = \"dep\", version = \"^1.2.0\" }\n";
    }
    {
        std::ofstream mod(testDir / "dep" / "lib.sph");
        mod << "<?php\nfn ok(): i32 { return 1; }\n";
    }

    std::string err;
    Lockfile lf;
    LockedPackage pkg;
    pkg.name = "dep";
    pkg.version = "2.0.0"; // Violates ^1.2.0
    pkg.source = "path:dep";
    pkg.checksum = Lockfile::computeDirSha256(testDir / "dep");
    lf.addOrUpdatePackage(pkg);
    CHECK(lf.toFile(testDir / "sph.lock"));
    CHECK(!PackageManager::verifyLockfile(testDir, err));
    CHECK(err.find("SemVer constraint mismatch") != std::string::npos);

    // Fix version to satisfy ^1.2.0 and sign checksum with RFC 8032 TEST 1 vector-like lock check
    lf.packages[0].version = "1.5.0";
    CHECK(lf.toFile(testDir / "sph.lock"));
    CHECK(PackageManager::verifyLockfile(testDir, err));

    // Traversal package name in lockfile rejected
    lf.packages[0].name = "../escape";
    CHECK(lf.toFile(testDir / "sph.lock"));
    CHECK(!PackageManager::verifyLockfile(testDir, err));

    std::filesystem::remove_all(testDir, ec);
}

} // namespace sph

