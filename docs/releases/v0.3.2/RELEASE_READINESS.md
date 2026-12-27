# SantientPHP v0.3.2 — Release Readiness Checklist & Sign-Off

**Release Version:** SantientPHP `v0.3.2`  
**Theme:** Reliability, Performance Telemetry, Security Hardening & Developer Tooling  
**Date:** 2026-12-27  
**Host Verified:** Windows 10 x86_64 (`x86_64-w64-windows-gnu`, GCC 15.2.0 / Binutils 2.45.1)

---

## 1. Mandatory Release Acceptance Gates

| Acceptance Gate | Scope Executed | Measured Result | Status |
| :--- | :--- | :--- | :--- |
| **C++ Suite (Release)** | Full `build/bin/sph_tests.exe` | `6788 passed, 0 failed` | PASS |
| **C++ Suite (Debug + Auto IR Verify)** | Full `build-debug/bin/sph_tests.exe` (`verifyEachPass` ON) | `6788 passed, 0 failed` | PASS |
| **Native `.sph` Suites (Release & Debug)** | `sphc test tests/sph` across all 5 suites (`test_binary_codecs`, `test_collections`, `test_image_wav_json`, `test_safety_and_platform`, `test_stdlib_v032`) | 18 executed tests passed, 0 failed (1 intentional `#[ignore]` in `test_image_wav_json.sph`) | PASS |
| **Differential IR/Backend Fuzzer** | `sph_diff_fuzz --iterations 200 --native 16` | Exit code `0` (`0` mismatches) | PASS |
| **Lexer & Parser Fuzzing** | `sph_fuzz_lp` (5,000 synthetic mutations) | Exit code `0` (`0` crashes) | PASS |
| **Allocator & Concurrency Integrity** | `Allocator v0.3.2`, `Slab` (`406/406`), `Memory Safety` (`4/4`), `Concurrency Stress` | 0 UAF/double-free findings; cross-thread `freed_history` false-positive fixed | PASS |
| **Profiler & Benchmark Reproducibility** | `python tools/benchmarks/run_benchmarks.py --warmup 2 --iterations 5 --update-docs` | All 13 workloads + large/multi-module compile metrics captured in `benchmarks/results.json` and [BENCHMARKS.md](BENCHMARKS.md) | PASS |
| **Security & Adversarial Tests** | `Security` (`12/12`), `Package` (`11/11`), `Manifest` (`5/5`), plus PE `objdump -p` check | HTTP/WS framing, traversal containment, Ed25519/lockfile checks, and `DYNAMIC_BASE` + `NX_COMPAT` (`00000160`) verified | PASS |
| **DAP / DWARF / LSP & VS Code** | `Debugger` (`3/3`), `DAP` (`1/1`), `DWARF` (`4/4`), `LSP` (`14/14`), `npm --prefix editors/vscode run compile` | Conditional/hit-count DAP, `.cfi_offset`, incremental LSP sync, `workspace/symbol`, and `tsc` compile clean | PASS |
| **Install, Upgrade & Uninstall** | `tools/verify_install.ps1` (clean install, `v0.3.1` -> `v0.3.2` upgrade, uninstall) | Exit code `0` (`sphc --version` = `0.3.2`, zero leftover binaries) | PASS |
| **Documentation & Release Reports** | Core, architecture, memory ownership, specification, tutorials, VS Code README, `BENCHMARKS.md`, `SECURITY_VERIFICATION.md`, `DEFECT_REGISTER.md` | All updated cleanly for `v0.3.2` | PASS |

---

## 2. CI / Cross-Platform Gates (`.github/workflows/ci.yml` & `release.yml`)

- **Linux Sanitizers (`ASan` + `UBSan` + `LSan`, `TSan`)**: Configured and wired in `.github/workflows/ci.yml` (executed on push/PR to `main` via GitHub Actions, as MSYS2 Windows hosts do not execute Linux/macOS targets locally).
- **ELF (`GNU_STACK` / `GNU_RELRO`) & Mach-O (`PIE`) Binary Security Checks**: Wired into `.github/workflows/ci.yml` and `.github/workflows/release.yml` alongside Windows PE checks.

---

## 3. Release Verdict

**READY FOR `v0.3.2` RELEASE** — All local P0/P1 reliability, compiler verification, profiler telemetry, security hardening, tooling, install/upgrade/uninstall, and full Release + Debug regression gates pass with zero failures.
