# SantientPHP v0.2.2 -- Engineering Defect Register

**Baseline Reference:** `v0.2.2-baseline` (`fd1aef3`)
**Date:** 2026-12-18

This register records all verified defects, security weaknesses, incomplete features, unsupported platforms, and performance limitations identified in `v0.2.2`. Each item maps directly to its remediation phase.

---

## 1. Security & Integrity Defects (Target: Phase 2)

| ID | Severity | Component / Location | Defect Description |
| :--- | :--- | :--- | :--- |
| **DEF-001** | **Critical** | `runtime/core/core.c:1481-1493` (`sph_crypto_sha256`) | Named `sha256`, but computes a 64-bit FNV-style hash formatted into 64 hex chars. Not FIPS 180-4 SHA-256. |
| **DEF-002** | **Critical** | `compiler/package/Lockfile.cpp:30-59` (`computeSha256`, `computeDirSha256`) | Uses the same FNV-style placeholder instead of genuine SHA-256; `computeDirSha256` iterates filesystem entries without deterministic sorting; `verifyLockfile` skips content hashing for `git:` dependencies. |
| **DEF-003** | **High** | `runtime/core/core.c:1473-1479` (`sph_random_u32`) | Uses an unseeded static `xorshift32` (`0x853c49e6`), producing identical deterministic sequences on every run and unsafe for security tokens. |
| **DEF-004** | **High** | `tools/sphc/main.cpp:1321` (`checkBounds`) | Array, slice, and null bounds checking is `false` by default in `sphc build`/`run`; out-of-bounds static array indexing is unchecked unless `--check-bounds` or `-g` is passed. |
| **DEF-005** | **Medium** | `tests/sph/test_safety_and_platform.sph:15-22`, `compiler/ir/IRGenerator.cpp:3875` | `test_null_deref_trap_panics` inside `unsafe` triggers an unrecovered Windows SEH `0xC0000005` crash instead of `longjmp` recovery in `sph_test_exec`. |
| **DEF-006** | **High** | `runtime/core/core.c:568` (`sph_free`) | Unrecognized/corrupted block magic headers fall through to raw `free(ptr)` instead of aborting, masking heap corruption and mixing managed slab frees with FFI `malloc` pointers. |
| **DEF-007** | **High** | `runtime/net/net.c`, `runtime/net/websocket.c` | Embedded HTTP/WebSocket server has zero TLS/HTTPS support; plaintext-only without documented reverse-proxy requirement. |

---

## 2. Exception Handling & Memory Management Defects (Target: Phase 3)

| ID | Severity | Component / Location | Defect Description |
| :--- | :--- | :--- | :--- |
| **DEF-008** | **Critical** | `runtime/compat/compat.c:1348-1349` (`g_sph_top_frame`, `g_sph_current_exception`) | Process-global exception frame list and current exception pointer; unsafe across OS threads and corrupts fiber stacks if `await`/yield occurs inside `try`. |
| **DEF-009** | **High** | `runtime/compat/compat.c:1372-1455` (`sph_setjmp`/`sph_longjmp`) | Hardcoded x86_64 naked inline assembly; blocks non-x86_64 targets (ARM64) and MSVC builds. |
| **DEF-010** | **High** | `compiler/ir/IRGenerator.cpp:2391-2395` (`visit(ThrowStmt&)`) | `throw` jumps directly via `sph_longjmp`, skipping lexical scope destructors (`Box`, `Rc`, `Arc`, `Vec`, `StringBuf`, `defer`) in unwound frames. |
| **DEF-011** | **High** | `compiler/ir/IRGenerator.cpp:106-115`, `runtime/core/core.c:1281-1288` | `sph_vec_destroy` frees the backing buffer without invoking element destructors for `Vec<Rc<T>>`, `Vec<Arc<T>>`, `Vec<Box<T>>`, `Vec<StringBuf>`, or `Vec<Vec<T>>`. |

---

## 3. Asynchronous Execution Defects (Target: Phase 4)

| ID | Severity | Component / Location | Defect Description |
| :--- | :--- | :--- | :--- |
| **DEF-012** | **High** | `runtime/async/async.c:552-592, 689-718` (`sph_promise_await`) | Awaiting a rejected promise (`SPH_PROMISE_REJECTED`) silently returns `p->value` instead of propagating failure (`Result<T, E>`). |
| **DEF-013** | **High** | `runtime/async/async.c` | No cooperative task cancellation (`CancellationToken` / `promise_cancel`), no refcounted promise teardown, and uncaught throws inside coroutines are not isolated to `Promise` rejection. |
| **DEF-014** | **Medium** | `runtime/async/async.c:315` (`g_event_loop`) | Single global event loop state; not isolated per worker thread. |

---

## 4. Backend, Platform & Performance Limitations (Target: Phases 5–6)

| ID | Severity | Component / Location | Defect Description |
| :--- | :--- | :--- | :--- |
| **DEF-015** | **Medium** | `tools/sphc/main.cpp:652` (`cmdBuild`), `compiler/codegen/llvm/LLVMEmitter.cpp` | `sphc build` always calls `X86_64CodeGen`; `LLVMEmitter` is not wired into `sphc build`/`run` or live `clang` parity tests in CI. |
| **DEF-016** | **Medium** | `compiler/codegen/` & `runtime/gui/` | No `AArch64CodeGen` and no macOS Cocoa/Metal GUI backend (`gui_macos.m`); macOS and Linux ARM64 are not natively buildable in `v0.2.2`. |
| **DEF-017** | **Medium** | `compiler/optimizer/Mem2RegPass.cpp`, `compiler/codegen/x86_64/X86_64CodeGen.cpp` | Missing `SROAPass` for stack/escape-demoted structs and missing `[base + idx*scale + disp]` operand folding in `X86_64CodeGen` (causing ~2.1x gap vs `gcc -O3` on `matmul`). |
| **DEF-018** | **Medium** | `tools/benchmarks/run_benchmarks.py` | Missing PHP 8 CLI JIT comparison, `i32` vs `int64` width mismatch in `matmul`, and 15--18 ms Windows `CreateProcess` overhead dominating ~20 ms microbenchmarks. |

---

## 5. Ecosystem, Testing & Hygiene Gaps (Target: Phases 7–8)

| ID | Severity | Component / Location | Defect Description |
| :--- | :--- | :--- | :--- |
| **DEF-019** | **Low** | `compiler/types/Type.cpp:7` | GCC `-Wswitch` compiler warning (`enumeration value 'Closure' not handled in switch`). |
| **DEF-020** | **Medium** | `docs/specification/`, `compiler/package/` | No formal PHP compatibility matrix; `SemVer.hpp` not wired into transitive dependency solving; `sph.ini` not parsed; stale `0.1.0` version strings in `sph.ini` & `PackageManager.cpp`. |
| **DEF-021** | **Medium** | `.github/workflows/ci.yml`, `CMakeLists.txt` | `ASAN_OPTIONS=detect_leaks=0` suppresses LeakSanitizer; no coverage instrumentation (`gcovr`/`lcov`) in CI; no sustained LibFuzzer/AFL++ campaign on `Json`/`net`/`compat`. |
| **DEF-022** | **Medium** | `stdlib/std/codec_deflate.sph`, `tests/sph/test_binary_codecs.sph` | Pre-existing `v0.2.2` failure in `test_deflate_fixed_huffman_vector` (fixed Huffman DEFLATE decoding returns mismatched payload). |
| **DEF-023** | **Medium** | `stdlib/std/image.sph`, `stdlib/std/json.sph`, `tests/sph/test_image_wav_json.sph` | Pre-existing `v0.2.2` failures in `test_bmp_tga_png_roundtrip`, `test_json_parser_and_stringify`, and `test_image_json_zero_leaks` (`Result::unwrap()` on `Err`). |
