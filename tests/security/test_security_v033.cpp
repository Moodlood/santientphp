#include "common/test_framework.hpp"
#include "compiler/manifest/Manifest.hpp"
#include "compiler/package/Lockfile.hpp"
#include "compiler/package/PackageManager.hpp"
#include "runtime/core/core.h"
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

namespace sph {

namespace {

int g_v033_csprng_mode = 0;

void trigger_v033_csprng_panic() {
    uint8_t buf[16] = {0};
    if (g_v033_csprng_mode == 1) {
        (void)sph_crypto_random_bytes(nullptr, 16);
    } else if (g_v033_csprng_mode == 2) {
        (void)sph_crypto_random_bytes(buf, -1);
    }
}

} // namespace

TEST_CASE("Security v0.3.3: Constant-time comparison resists mismatched prefix, length, and embedded NULs") {
    // Positive cases
    CHECK_EQ(sph_crypto_timingsafe_eq("s3cr3t_t0ken_v033", "s3cr3t_t0ken_v033"), 1);
    CHECK_EQ(sph_crypto_timingsafe_eq("", ""), 1);

    // Negative / differing byte positions & lengths
    CHECK_EQ(sph_crypto_timingsafe_eq("s3cr3t_t0ken_v033", "X3cr3t_t0ken_v033"), 0);
    CHECK_EQ(sph_crypto_timingsafe_eq("s3cr3t_t0ken_v033", "s3cr3t_t0ken_v034"), 0);
    CHECK_EQ(sph_crypto_timingsafe_eq("s3cr3t", "s3cr3t_longer"), 0);
    CHECK_EQ(sph_crypto_timingsafe_eq(nullptr, "abc"), 0);
    CHECK_EQ(sph_crypto_timingsafe_eq("abc", nullptr), 0);

    // Binary constant-time comparison with embedded NUL bytes
    const uint8_t b1[8] = {1, 0, 2, 3, 0, 5, 6, 7};
    const uint8_t b2[8] = {1, 0, 2, 3, 0, 5, 6, 8};
    CHECK_EQ(sph_crypto_timingsafe_memeq(b1, 8, b1, 8), 1);
    CHECK_EQ(sph_crypto_timingsafe_memeq(b1, 8, b2, 8), 0);
    CHECK_EQ(sph_crypto_timingsafe_memeq(b1, 7, b1, 8), 0);
    CHECK_EQ(sph_crypto_timingsafe_memeq(nullptr, 4, b1, 4), 0);
    CHECK_EQ(sph_crypto_timingsafe_memeq(b1, -1, b1, -1), 0);
}

TEST_CASE("Security v0.3.3: Symlink and longest-prefix path containment blocks escapes") {
    namespace fs = std::filesystem;
    fs::path tmp = fs::temp_directory_path() / "sph_v033_symlink_root";
    fs::path insideRoot = tmp / "sandbox";
    fs::path outsideDir = tmp / "outside_secret";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(insideRoot / "subdir", ec);
    fs::create_directories(outsideDir, ec);
    {
        std::ofstream f(outsideDir / "secret.txt");
        f << "TOP_SECRET";
    }

    std::string rootStr = insideRoot.string();
    std::string validExisting = (insideRoot / "subdir").string();
    std::string validFuture = (insideRoot / "subdir/newfile.txt").string();
    std::string siblingAttack = (tmp / "sandbox_evil/pwn.txt").string();

    CHECK_EQ(sph_path_resolve_within_root(rootStr.c_str(), validExisting.c_str()), 1);
    CHECK_EQ(sph_path_resolve_within_root(rootStr.c_str(), validFuture.c_str()), 1);
    CHECK_EQ(sph_path_resolve_within_root(rootStr.c_str(), "subdir/relative_new.txt"), 1);
    CHECK_EQ(sph_path_resolve_within_root(rootStr.c_str(), siblingAttack.c_str()), 0);
    CHECK_EQ(sph_path_resolve_within_root(rootStr.c_str(), "../outside_secret/secret.txt"), 0);

    // Real filesystem symlink test (when OS allows unprivileged symlink creation)
    fs::path symEscape = insideRoot / "link_out";
    fs::create_directory_symlink(outsideDir, symEscape, ec);
    if (!ec) {
        std::string viaLink = (symEscape / "secret.txt").string();
        std::string viaFutureLink = (symEscape / "nonexistent_child/drop.txt").string();
        CHECK_EQ(sph_path_resolve_within_root(rootStr.c_str(), viaLink.c_str()), 0);
        CHECK_EQ(sph_path_resolve_within_root(rootStr.c_str(), viaFutureLink.c_str()), 0);
    }

    fs::remove_all(tmp, ec);
}

TEST_CASE("Security v0.3.3: CSPRNG produces non-trivial entropy and traps invalid inputs") {
    std::array<uint8_t, 32> r1{};
    std::array<uint8_t, 32> r2{};
    CHECK_EQ(sph_crypto_random_bytes(r1.data(), static_cast<int64_t>(r1.size())), 1);
    CHECK_EQ(sph_crypto_random_bytes(r2.data(), static_cast<int64_t>(r2.size())), 1);
    CHECK(std::memcmp(r1.data(), r2.data(), r1.size()) != 0);

    bool allZero = true;
    for (uint8_t b : r1) {
        if (b != 0) allZero = false;
    }
    CHECK(!allZero);

    g_v033_csprng_mode = 1;
    CHECK_EQ(sph_test_exec("v033_csprng_null", trigger_v033_csprng_panic, 1), 1);
    g_v033_csprng_mode = 2;
    CHECK_EQ(sph_test_exec("v033_csprng_neg", trigger_v033_csprng_panic, 1), 1);
    g_v033_csprng_mode = 0;
}

} // namespace sph

