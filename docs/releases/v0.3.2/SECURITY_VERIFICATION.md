# SantientPHP v0.3.2 — Security & Binary Hardening Verification Report

**Document Status:** Release Security Verification Record  
**Release:** SantientPHP v0.3.2  
**Date:** 2026-12-27  
**Platform Verified:** Windows 10 x86_64 (`x86_64-w64-windows-gnu`, GCC 15.2.0 / Binutils 2.45.1)

---

## 1. Security Boundary Test Coverage (Positive, Negative, Adversarial)

Every Phase 4 security boundary is verified in `tests/security/test_process_and_net_security.cpp` and `tests/security/test_security_adversarial_v032.cpp` (integrated into the `Security` test group in `sph_tests`):

| Security Domain | Key Components Audited | Verification Cases |
| :--- | :--- | :--- |
| **Allocator & Ownership Provenance** | `runtime/core/core.c` (`sph_alloc`, `sph_alloc_aligned`, `sph_free`, `sph_mem_validate_ptr`, `sph_rc_*`, `sph_arc_*`) | Double-free detection, global registry provenance before thread-local `freed_history`, `Rc`/`Arc` saturation and underflow panic traps, alignment validation (`sph_alloc_aligned`), cross-thread orphan chunk cleanup |
| **HTTP Request Framing & Smuggling** | `runtime/net/net.c` (`sph_http_validate_request`, `sph_server_read_request`, `sph_http_request`) | Valid GET/POST with `Content-Length` framing over loopback sockets; incomplete/missing delimiter rejection; conflicting duplicate `Content-Length` rejection; `Content-Length` + `Transfer-Encoding` smuggling rejection; header flood (>128 headers) & request-line (>8192B) caps; Slowloris deadline timeout rejection |
| **WebSocket RFC 6455 Framing** | `runtime/net/websocket.c` (`sph_ws_validate_frame_header`, `sph_ws_recv`, `sph_ws_recv_exact_timeout`) | Valid masked client->server and unmasked server->client frames; invalid opcode & non-zero `RSV` rejection; fragmented or >125B control frame rejection; server-side unmasked frame rejection; >16 MiB frame rejection; non-minimal length encoding rejection; slow-trickle mid-frame timeout |
| **Filesystem Path & Env Containment** | `runtime/core/core.c` (`sph_path_is_within_root`, `sph_file_*`, `sph_env_set`), `stdlib/std/fs.sph` (`path_is_within_root`) | Safe relative/normalized subpaths allowed; `..` traversal, prefix-escape sibling paths, embedded control bytes, NTFS alternate data stream colons, empty/`=` env names rejected; HTTP/mock hook URL reads preserved safely |
| **Supply Chain, Crypto & Manifests** | `compiler/manifest/Manifest.cpp`, `compiler/package/PackageManager.cpp`, `compiler/package/Lockfile.cpp` | RFC 8032 Ed25519 signature verification & tampering rejection; malformed TOML/unclosed quotes/sections rejected; duplicate lockfile entries rejected; `path:` traversal and manifest-to-lockfile dependency substitution rejected |
| **Process Spawn & Linker Safety** | `compiler/common/Process.cpp`, `compiler/codegen/Linker.cpp` | Argument quoting (`quoteWindowsArg`), sanitizer & library name allowlists (`isValidLibraryName`, `isValidSanitizerList`) blocking shell/linker flag injection |

---

## 2. Binary & Platform Hardening Verification

### 2.1 Windows PE Flags (Verified Locally via `objdump -p`)

Inspected `build/bin/sphc.exe` and compiled `.sph` executables (`sphc.exe build examples/hello.sph -O2`):
- `DllCharacteristics 00000160`
- `DYNAMIC_BASE` (ASLR enabled)
- `NX_COMPAT` (DEP/NX enabled)

### 2.2 CI/CD Automated Binary Checks (`.github/workflows/ci.yml` & `release.yml`)

- **Windows:** `objdump -p` checks asserting both `DYNAMIC_BASE` and `NX_COMPAT` on `sphc.exe`, sample compiled `.sph` executables, and packaged release artifacts.
- **Linux:** `readelf -l` checks verifying non-executable stack (`GNU_STACK` without `RWE`) and `GNU_RELRO` on `sphc`, compiled `.sph` executables, and release tarball binaries.
- **macOS (Tier 2):** `otool -hv` verification for Mach-O `PIE` flags on `sphc`.
- **Sanitizers (Linux CI):** AddressSanitizer + UndefinedBehaviorSanitizer + LeakSanitizer (`SPH_SANITIZE=address`) and ThreadSanitizer (`SPH_SANITIZE=thread`) workflows active.

