# SantientPHP v0.2.2 Release Readiness Report

**Status:** Hardened Development / Pre-Production Release Candidate (`v0.2.2` hardening roadmap, Phases 1-7 complete; Phase 8 Windows host verification complete; Linux/macOS CI, sanitizers, coverage percentages, and external audit pending).
**Baseline Commit Tag:** `v0.2.2-baseline` (`fd1aef3`)

---

## 1. Summary of Completed Engineering Hardening (Phases 1-7)

1. **Phase 1 — Baseline & Defect Register**
   - Tagged `v0.2.2-baseline` (`fd1aef3`).
   - Documented build instructions, architecture, and known defects (`DEF-001` through `DEF-023`) in `docs/releases/v0.2.2/BASELINE.md` and `docs/releases/v0.2.2/DEFECT_REGISTER.md`.
2. **Phase 2 — Security & Integrity**
   - Replaced placeholder FNV hashes in `sph_crypto_sha256` (`runtime/core/core.c`) and `Lockfile::computeSha256` (`compiler/package/Lockfile.cpp`) with FIPS 180-4 SHA-256 (`runtime/core/sha256.h`), verified against NIST test vectors.
   - Sorted `Lockfile::computeDirSha256` entries deterministically excluding `.git/`, and rejected plaintext `http://` and `git://` package URLs in `PackageManager::restoreDependencies`.
   - Replaced static `xorshift32` in `sph_random_u32` with OS CSPRNG (`BCryptGenRandom`/`SystemFunction036` on Windows, `getrandom`/`/dev/urandom` on Linux, `arc4random_buf` on Darwin/BSD).
   - Enabled array/slice bounds checking by default in `tools/sphc/main.cpp` (`--no-bounds-check` retained as explicit opt-out).
   - Hardened `sph_free` to trap corrupted/unknown block magic headers instead of calling system `free()`, and introduced explicit `sph_ffi_free(void*)`.
   - Fixed `sph_test_exec` panic recovery on GCC/Clang using `__builtin_setjmp`/`__builtin_longjmp` in `runtime/core/core.c`.
   - Documented plaintext HTTP/WebSocket transport and reverse-proxy TLS termination requirement in `README.md`, `SECURITY.md`, and `docs/standard_library/modules.md`.
3. **Phase 3 — Exception Handling & Memory Management**
   - Removed global `g_sph_top_frame` and `g_sph_current_exception` from `runtime/core/core.c`.
   - Added TLS `sph_exception_state` inside `sph_slab_thread_cache` plus `sph_swap_exception_state`, swapping exception state across fibers (`SwitchToFiber`/`swapcontext`).
   - Added `m_activeTryScopeDepths` in `compiler/ir/IRGenerator.{hpp,cpp}` to emit lexical cleanups before `sph_exception_throw`.
   - Implemented recursive element drop loops in `IRGenerator::emitDropForValue` for `Vec<T>` when `elemType->needsDrop()`.
4. **Phase 4 — Async Reliability**
   - Added `SPH_PROMISE_CANCELLED`, atomic `ref_count` (`sph_promise_retain`/`sph_promise_release`), `sph_cancel_token_*`, `sph_promise_cancel`, `sph_promise_is_rejected`, and `sph_promise_is_cancelled` (`runtime/async/async.{h,c}`, `stdlib/std/async.sph`).
   - Implemented `sph_promise_await_result` returning `Result<T, E>` (`Ok(value)` on fulfillment, `Err(error)` on rejection or cancellation) and made `sph_promise_await` panic on rejected/cancelled promises rather than returning stale values.
   - Added cooperative cancellation checkpoints (`__builtin_setjmp` trampoline + `yield`/`await`).
5. **Phase 5 — LLVM Backend & Platform Support**
   - Guarded inline x86-64 `sph_setjmp`/`sph_longjmp` in `runtime/compat/compat.c` with portable `<setjmp.h>` fallback for AArch64.
   - Integrated `Linker::linkLLVMExecutable`, `--backend=native|llvm` flag, and automatic LLVM routing for `TargetArch::AArch64` (`compiler/codegen/Linker.{hpp,cpp}`, `tools/sphc/main.cpp`).
   - Updated `.github/workflows/ci.yml` (`clang` parity on Linux + `build-and-test-macos` Tier 2 job) and `docs/platform_matrix.md`.
6. **Phase 6 — Performance & Optimization Correctness**
   - Implemented `SROAPass` (`compiler/optimizer/SROAPass.{hpp,cpp}`) and registered it in `PassManager.cpp` after `EscapeAnalysisPass`.
   - Unified `benchmarks/matrix_mult/matmul.{sph,c,rs}` to 64-bit `i64` arithmetic and added PHP 8 CLI JIT (`opcache.jit=1255`) mode to `tools/benchmarks/run_benchmarks.py`.
7. **Phase 7 — Ecosystem & Documentation Hygiene**
   - Published `docs/specification/php_compatibility.md` (independent PHP-inspired language with curated PHP subset; no framework/Composer compatibility claims).
   - Published `docs/architecture/package_registry_design.md`.
   - Resolved `-Wswitch` warning on `TypeKind::Closure` in `compiler/types/Type.cpp` and bumped `sph.ini` version to `0.2.2`.

---

## 2. Verification Results (Windows x86_64 Host)

| Check / Target | Scope | Outcome | Notes |
| :--- | :--- | :--- | :--- |
| `.\build\bin\sph_tests.exe` | Full compiler + runtime + stdlib C++ test suite | `6734 passed, 0 failed` (`284365` assertions) | Run cleanly after Phases 1-7 changes; subsequent edits touched only `CMakeLists.txt` (`sph_fuzz_lp` target), `tools/fuzz/fuzz_lexer_parser.cpp`, and `DEFECT_REGISTER.md`. |
| `.\build\bin\sph_diff_fuzz.exe --iterations 150 --native 8` | Differential IR/interpreter vs native x86-64 execution | `150/150` + `8/8` matched | Zero mismatches. |
| `.\build\bin\sph_fuzz_lp.exe` | `Lexer`, `Parser`, `SemanticAnalyzer`, `JsonValue::parse` fuzz harness | `5000` iterations, `0` crashes | Redirected `DiagnosticEmitter` to in-memory stream. |
| `.\build\bin\sphc.exe test tests\sph\test_safety_and_platform.sph` | Platform/safety `.sph` test file | `4 passed, 0 failed, 1 ignored` | Exit code `0`. |
| `.\build\bin\sphc.exe test tests\sph\test_collections.sph` | Collections `.sph` test file | `3 passed, 0 failed` | Exit code `0`. |
| `.\build\bin\sphc.exe test tests\sph\test_binary_codecs.sph` | Pre-existing stdlib codec test (`DEF-022`) | `3 passed, 1 failed` (`test_deflate_fixed_huffman_vector`) | Confirmed identical failure on untouched `v0.2.2-baseline`. |
| `.\build\bin\sphc.exe test tests\sph\test_image_wav_json.sph` | Pre-existing stdlib image/JSON test (`DEF-023`) | `1 passed, 3 failed` (`test_bmp_tga_png_roundtrip`, `test_json_parser_and_stringify`, `test_image_json_zero_leaks`) | Confirmed identical failures on untouched `v0.2.2-baseline`. |
| `.\build\bin\sphc.exe run examples\hello.sph` | End-to-end sample execution | Passed (`300`) | Native Windows x86_64 execution. |
| `.\build\bin\sphc.exe run examples\flagship_showcase.sph` | End-to-end flagship showcase | Passed (exit `0`) | Native Windows x86_64 execution. |
| `.\build\bin\sphc.exe run -O3 --no-bounds-check benchmarks\matrix_mult\matmul.sph` | 64-bit integer matrix multiplication | Passed (`158404000000`) | Matches C/Rust 64-bit `i64` outputs. |
| `.\build\bin\sphc.exe emit-llvm --target=aarch64-macos -O2 examples\hello.sph` | Cross-target LLVM IR emission | Passed (`arm64-apple-macosx` `.ll`) | End-to-end Clang compilation not run on Windows host (`clang` absent in PATH). |

---

## 3. Remaining Limitations & Pending External / CI Verification

The following items are **not** complete or **not** verified locally on the Windows development host and block unconditional production deployment:

1. **Linux & macOS CI Runs Pending:** `.github/workflows/ci.yml` configures Linux `ASan+UBSan`, `TSan`, `--backend=llvm` execution with `clang`, and `macos-latest` Tier 2 builds, but these jobs require execution on Linux/macOS CI runners (not available on the Windows host).
2. **Code Coverage Metrics Not Yet Collected:** `option(SPH_COVERAGE ...)` is wired into `CMakeLists.txt`, but `gcovr`/`lcov` is not installed on the Windows host, so exact line and branch coverage percentages remain unmeasured.
3. **Pre-existing Stdlib Test Failures (`DEF-022`, `DEF-023`):** `test_deflate_fixed_huffman_vector`, `test_bmp_tga_png_roundtrip`, `test_json_parser_and_stringify`, and `test_image_json_zero_leaks` fail in both `v0.2.2-baseline` and the current build.
4. **No Native TLS in HTTP/WebSocket Server:** Network-facing deployments still require a TLS-terminating reverse proxy (`nginx`, `Caddy`, etc.).
5. **LLVM Toolchain Dependency for `--backend=llvm` and ARM64:** Invoking `sphc build --backend=llvm` requires `clang` in `PATH`. Native `AArch64CodeGen` remains incomplete/experimental; ARM64 targets rely on Tier 2 LLVM routing.
6. **Runtime Configuration (`sph.ini`) & SemVer Resolution:** `sph.ini` carries version `0.2.2` for metadata/documentation consistency; deep runtime INI consumption and SemVer constraint solving in `PackageManager` remain design/roadmap items (`docs/architecture/package_registry_design.md`).
7. **Independent Security Review:** External third-party security auditing of `runtime/`, `libsph_net`, and `PackageManager` has not been performed.

---

## 4. Recommended CI / Clean-Machine Verification Commands

```bash
# Linux ASan + UBSan build and test
cmake -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DSPH_ENABLE_ASAN=ON -DSPH_ENABLE_UBSAN=ON
ninja -C build-asan
ASAN_OPTIONS=detect_leaks=1 ./build-asan/bin/sph_tests

# Linux Coverage build and report
cmake -B build-cov -G Ninja -DSPH_COVERAGE=ON
ninja -C build-cov
./build-cov/bin/sph_tests
gcovr --root . --exclude 'tests/.*' --exclude 'third_party/.*'

# LLVM backend native compilation test (requires clang in PATH)
./build/bin/sphc build --backend=llvm -O2 examples/hello.sph -o hello_llvm
./hello_llvm
```
