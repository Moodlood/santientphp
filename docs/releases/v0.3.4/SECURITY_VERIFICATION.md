# SantientPHP v0.3.4 -- Security & Binary Hardening Verification Report

**Document Status:** Release Security Verification Record  
**Release:** SantientPHP v0.3.4  
**Date:** 2026-12-29  
**Platform Verified:** Windows 10 x86_64 (`x86_64-w64-windows-gnu`, GCC 15.2.0 / Binutils 2.45.1)

---

## 1. v0.3.4 Security & Integrity Additions

| Domain | Key Components Audited | Verification Cases |
| :--- | :--- | :--- |
| **Runtime Soft Memory Ceiling & Config** | `compiler/config/IniConfig.{hpp,cpp}`, `runtime/core/core.{h,c}` (`sph_runtime_configure_limits`, `sph_set_memory_limit`, `sph_committed_reserve`) | Active `sph.ini` / `--memory-limit` baked ceiling enforcement, `SPH_MEMORY_LIMIT` startup override, runaway allocation traps (`tests/runtime/test_config_memlimit_v034.cpp`) |
| **SHA-256 Zeroization & HMAC-SHA256** | `runtime/core/sha256.h` (`sph_sha256_update`, `sph_sha256_secure_zero`, `sph_hmac_sha256_*`), `runtime/core/core.c` (`sph_crypto_hmac_sha256`, `sph_crypto_hmac_sha256_verify`, `sph_crypto_zero`), `stdlib/std/crypto.sph` | 64-byte block-strided streaming FIPS 180-4 vectors, scrubbed digest context bytes, RFC 4231 HMAC-SHA256 test vectors, case-insensitive 64-hex constant-time signature verification (`tests/security/test_security_v034.cpp` + `test_stdlib_v034_hmac_and_json_escape`) |
| **Streaming Lockfile & Symlink Containment** | `compiler/package/Lockfile.cpp` (`computeFileSha256`, `computeDirSha256`) | Multi-chunk 64 KB streaming SHA-256 digest matching, rejection of symlinks escaping package directory boundaries (`tests/security/test_security_v034.cpp`) |
| **Prior Hardening Suites Retained** | `runtime/net/`, `runtime/core/`, `compiler/manifest/`, `compiler/package/` | Existing v0.3.2/v0.3.3 HTTP smuggling, RFC 6455 WebSocket, path traversal, Ed25519, allocator provenance, and process spawn tests remain 100% green (`6,814` total passing C++ tests) |

---

## 2. Binary & Platform Hardening Verification

### 2.1 Windows PE Flags (Verified Locally via `objdump -p`)

Inspected `build_rel/bin/sphc.exe` and `build_rel/bin/sphc.exe build examples/hello.sph -O2 --no-cache`:
- Size (`hello -O2 --no-cache`): `96,768` bytes (`94.5 KB`)
- `DllCharacteristics 00000160`
- `DYNAMIC_BASE` (`ASLR` enabled)
- `NX_COMPAT` (`DEP/NX` enabled)

### 2.2 CI/CD Automated Cross-Platform Verification (`.github/workflows/ci.yml` & `playground.yml`)

- **Windows & Linux x86_64:** Release unit tests, native `.sph` tests, and binary security flag assertions (`DYNAMIC_BASE`/`NX_COMPAT` on Windows; `GNU_STACK` non-executable + `GNU_RELRO` on Linux).
- **Linux Sanitizers & Coverage:** ASan + UBSan + LSan, ThreadSanitizer, and GCC `gcovr` coverage.
- **macOS ARM64 & WASM:** `macOS ARM64 Tier 2` (`LLVM Backend`) and `sphc.wasm` + Node.js verification.

