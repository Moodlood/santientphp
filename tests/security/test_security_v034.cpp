#include "common/test_framework.hpp"
#include "compiler/package/Lockfile.hpp"
#include "runtime/core/core.h"
#include "runtime/core/sha256.h"
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace sph {

TEST_CASE("Security v0.3.4: Block-strided SHA-256 matches FIPS 180-4 across arbitrary streaming boundaries and wipes context") {
    // FIPS 180-4 multi-block vector: "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"
    const std::string msg = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    const std::string expected = "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1";

    char oneShot[65];
    sph_sha256_hex(reinterpret_cast<const uint8_t*>(msg.data()), msg.size(), oneShot);
    CHECK_EQ(std::string(oneShot), expected);

    // Stream across 1, 7, 13, 64, 65 byte boundaries on a 200-byte payload
    std::string big(200, 'A');
    for (size_t i = 0; i < big.size(); ++i) {
        big[i] = static_cast<char>('a' + (i % 26));
    }
    char bigOneShot[65];
    sph_sha256_hex(reinterpret_cast<const uint8_t*>(big.data()), big.size(), bigOneShot);

    for (size_t step : {size_t{1}, size_t{7}, size_t{19}, size_t{63}, size_t{64}, size_t{65}}) {
        sph_sha256_ctx ctx;
        sph_sha256_init(&ctx);
        size_t off = 0;
        while (off < big.size()) {
            size_t chunk = std::min(step, big.size() - off);
            sph_sha256_update(&ctx, reinterpret_cast<const uint8_t*>(big.data() + off), chunk);
            off += chunk;
        }
        uint8_t digest[32];
        sph_sha256_final(&ctx, digest);

        // Verify ctx was securely zeroed by sph_sha256_final
        bool allZero = true;
        const auto* rawCtx = reinterpret_cast<const uint8_t*>(&ctx);
        for (size_t k = 0; k < sizeof(ctx); ++k) {
            if (rawCtx[k] != 0) {
                allZero = false;
                break;
            }
        }
        CHECK(allZero);

        static const char hex[] = "0123456789abcdef";
        std::string got;
        for (uint8_t b : digest) {
            got.push_back(hex[(b >> 4) & 0x0f]);
            got.push_back(hex[b & 0x0f]);
        }
        CHECK_EQ(got, std::string(bigOneShot));
    }
}

TEST_CASE("Security v0.3.4: RFC 4231 HMAC-SHA256 vectors, constant-time verify, and sph_crypto_zero") {
    // RFC 4231 Test Case 2: Key = "Jefe", Data = "what do ya want for nothing?"
    char* mac2 = sph_crypto_hmac_sha256("Jefe", "what do ya want for nothing?");
    CHECK(mac2 != nullptr);
    if (mac2) {
        CHECK_EQ(std::string(mac2),
                 std::string("5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"));
        sph_ffi_free(mac2);
    }
    CHECK_EQ(sph_crypto_hmac_sha256_verify(
                 "Jefe", "what do ya want for nothing?",
                 "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"), 1);
    CHECK_EQ(sph_crypto_hmac_sha256_verify(
                 "Jefe", "what do ya want for nothing?",
                 "5BDCC146BF60754E6A042426089575C75A003F089D2739839DEC58B964EC3843"), 1);
    CHECK_EQ(sph_crypto_hmac_sha256_verify(
                 "Jefe", "what do ya want for nothing?",
                 "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3840"), 0);
    CHECK_EQ(sph_crypto_hmac_sha256_verify("Jefe", "tampered", "short"), 0);

    // RFC 4231 Test Case 6: 131-byte key (> 64-byte block size)
    std::vector<uint8_t> longKey(131, 0xaa);
    const std::string data6 = "Test Using Larger Than Block-Size Key - Hash Key First";
    char hex6[65];
    sph_hmac_sha256_hex(longKey.data(), longKey.size(),
                        reinterpret_cast<const uint8_t*>(data6.data()), data6.size(), hex6);
    CHECK_EQ(std::string(hex6),
             std::string("60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54"));

    // Verify sph_crypto_zero wipes sensitive buffer
    uint8_t secret[32];
    std::memset(secret, 0x5A, sizeof(secret));
    sph_crypto_zero(secret, sizeof(secret));
    for (uint8_t b : secret) {
        CHECK_EQ(static_cast<int>(b), 0);
    }
}

TEST_CASE("Security v0.3.4: Streaming Lockfile SHA-256 handles multi-chunk files and rejects escaping symlinks") {
    auto tmpDir = std::filesystem::temp_directory_path() / "sph_v034_lockfile_stream";
    auto outDir = std::filesystem::temp_directory_path() / "sph_v034_lockfile_outside";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::remove_all(outDir, ec);
    std::filesystem::create_directories(tmpDir, ec);
    std::filesystem::create_directories(outDir, ec);

    // Write > 64 KB file (140 KB) to exercise multi-chunk streaming in computeFileSha256
    std::string bigPayload(140000, 'x');
    for (size_t i = 0; i < bigPayload.size(); i += 97) {
        bigPayload[i] = static_cast<char>('0' + (i % 10));
    }
    auto bigFile = tmpDir / "payload.bin";
    {
        std::ofstream out(bigFile, std::ios::binary);
        out.write(bigPayload.data(), static_cast<std::streamsize>(bigPayload.size()));
    }
    CHECK_EQ(Lockfile::computeFileSha256(bigFile), Lockfile::computeSha256(bigPayload));
    CHECK(!Lockfile::computeDirSha256(tmpDir).empty());

    auto outsideSecret = outDir / "secret.txt";
    {
        std::ofstream out(outsideSecret);
        out << "outside";
    }
    auto escapeLink = tmpDir / "escape_link.txt";
    std::filesystem::create_symlink(outsideSecret, escapeLink, ec);
    if (!ec && std::filesystem::is_symlink(escapeLink, ec)) {
        CHECK_EQ(Lockfile::computeDirSha256(tmpDir), std::string(""));
    }

    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::remove_all(outDir, ec);
}

} // namespace sph

