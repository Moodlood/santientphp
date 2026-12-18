# SantientPHP v0.2.2 -- Engineering Baseline & Reproduction Guide

**Reference Commit:** `fd1aef3` (`v0.2.2-baseline` tag)
**Date:** 2026-12-18
**Verification Host:** Windows 10 Pro x86_64 (`x86_64-w64-windows-gnu`), MinGW-w64 UCRT64 GCC 15.2.0, GNU `ld` 2.45.1, CMake, Ninja
**Codebase Footprint:** 239 source files, 73,096 LOC (`compiler/`: 34,403; `runtime/`: 9,449; `stdlib/`: 7,764; `tests/`: 18,599; `tools/`: 2,881)

---

## 1. Purpose

This document freezes and records the exact engineering state of **SantientPHP `v0.2.2`** (`fd1aef3`) prior to executing the 8-phase hardening roadmap. It provides another developer with exact instructions to build from a clean checkout, execute all automated test suites, and reproduce the recorded baseline metrics.

---

## 2. Current Architecture & Subsystem Summary

### 2.1 Compiler Pipeline (`compiler/`, `tools/sphc/main.cpp`)
1. **Frontend:** `SourceManager` -> `Lexer` -> recursive-descent `Parser` -> `SemanticAnalyzer` (scoped symbols, type inference, AST-cloning generic monomorphization) -> `BorrowChecker` (statement-level CFG backward liveness & non-lexical lifetime checks).
2. **Intermediate Representation (`SPHIR`):** Typed SSA/CFG IR (`IRModule`, `IRFunction`, `IRBasicBlock`, `IRInstruction` with 38 opcodes) validated by `IRVerifier` both pre- and post-optimization.
3. **Optimizer (`PassManager`):** Iterative fixed-point passes across `-O1`, `-O2`, `-O3`, `-Os`, `-Oz` (`CriticalEdgeSplittingPass`, `Mem2RegPass`, `StoreToLoadForwardingPass`, `EscapeAnalysisPass` with loop-local stack-slot reuse, `ConstantFoldingPass`, `AlgebraicSimplificationPass`, `CommonSubexpressionEliminationPass`, `LoopInvariantCodeMotionPass`, `StrengthReductionPass`, `LoopUnrollPass`, `ControlFlowOptimizationPass`, `TailCallPass`, `DeadStoreEliminationPass`, `DeadCodeEliminationPass`, and `-O3` `FunctionInliningPass`).
4. **Code Generation & Linking:** `X86_64CodeGen` (Poletto-Sarkar `LinearScanAllocator`, parallel `Phi` copy resolution, Win64 & SysV64 ABIs, peephole pass, DWARF/CFI) emits `.s` assembly; `Linker` invokes host `gcc` with `-s -pipe -Wl,--gc-sections` and selective modular archives (`analyzeModuleRuntimeDeps`). `LLVMEmitter` emits textual `.ll` IR (`sphc emit-llvm`) but is not yet wired into `sphc build`.

### 2.2 Modular C11 Runtime (`runtime/`)
- **`libsph_core.a` (`runtime/core/core.c`):** 5-tier thread-local slab allocator (`32B`--`512B`) with `SPHS`/`DEAD`/`LARG`/`LDEA` canaries, 512-entry `freed_history`, lock-free `remote_free` reclamation, `Rc<T>`, `Arc<T>`, `Arena`, `StringBuf`/`FmtBuf`, `Vec<T>`, SIMD helpers, bounds/null trap handlers, and DbgHelp/POSIX crash backtraces.
- **`libsph_async.a` (`runtime/async/async.c`):** 1:1 OS threads (`CreateThread` / `pthread_create`), `Mutex` (`CRITICAL_SECTION` / `pthread_mutex_t`), `__atomic_*` atomics, atomic CAS `Promise`, and single-threaded cooperative 64 KB stackful fibers (`CreateFiber` / `ucontext_t`).
- **`libsph_net.a` (`runtime/net/`):** Plaintext TCP/HTTP sockets, `epoll_engine` / `WSAPoll`, and RFC 6455 WebSocket client/framing (`websocket.c`, genuine SHA-1).
- **`libsph_compat.a` (`runtime/compat/compat.c`):** Dynamic `sph_value` tagged union, associative `sph_array`, `sph_object`, SQLite PDO, WinHTTP/cURL, and global-frame x86_64 `sph_setjmp`/`sph_longjmp` exceptions.
- **`libsph_gui.a` (`runtime/gui/`):** Win32 native controls and Linux X11/GLX + `epoll`/`eventfd` backend, 32-bit RGBA SIMD canvas, WebView bridge, and audio helpers.

### 2.3 Package Management (`compiler/package/`)
- `sph.toml` manifest parsing (`Manifest.cpp`), project scaffolding (`sphc new`/`init`), `SemVer.hpp` parser (not yet wired into transitive dependency solving), and `sph.lock` generation/verification (`Lockfile.cpp`) supporting `path:` and pinned `git:` commits.

---

## 3. Reproducible Clean Build & Test Instructions

From a clean checkout at tag `v0.2.2-baseline`:

```powershell
# 1. Configure and build all 120 targets out-of-tree
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++
ninja -C build

# 2. Install into an isolated prefix (optional verification)
cmake --install build --prefix dist/clean_install

# 3. Run full C++ unit, compiler, runtime, and stress test suite
.\build\bin\sph_tests.exe

# 4. Run differential IR/codegen fuzzer
.\build\bin\sph_diff_fuzz.exe --iterations 100 --native 6

# 5. Verify CLI toolchain and sample programs
.\build\bin\sphc.exe doctor
.\build\bin\sphc.exe run examples/hello.sph
.\build\bin\sphc.exe run examples/flagship_showcase.sph
```

On Ubuntu Linux x86_64 (with `libx11-dev libgl1-mesa-dev libsqlite3-dev xvfb` installed):
```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C build
xvfb-run -a ./build/bin/sph_tests
./build/bin/sph_diff_fuzz --iterations 200 --native 10
```

---

## 4. Recorded Baseline Test Results (`v0.2.2-baseline`)

### 4.1 `sph_tests.exe` (Clean Out-of-Tree Release Build)
- **Result:** `6726 passed, 0 failed.` (exit code `0`)
- **Total Assertions:** `284,312`
- **Breakdown:** `1,172` hand-authored `TEST_CASE` functions + `5,554` parameterized exhaustive variations across 45 C++ test files (`LsraExhaustive`: 1001, `Mem2RegExhaustive`: 1000, `BorrowCheckerNllExhaustive`: 1000, `NetExhaustive`: 600, `DominanceExhaustive`: 600, `TcoExhaustive`: 500, `EscapeAnalysisExhaustive`: 453, `SlabExhaustive`: 400, plus frontend/optimizer/codegen/stdlib/concurrency/memory/tooling suites).

### 4.2 `sph_diff_fuzz.exe`
- **Result:** `50/50` in-memory `IRVerifier` + `PassManager::setVerifyEachPass(true)` (`-O0`..`-O3`) + `LLVMEmitter` + `X86_64CodeGen` iterations passed; `4/4` native `-O0` vs `-O3` compiled binary parity checks matched.

### 4.3 Known Baseline Failure in Self-Hosted `.sph` Suite
- `sphc test --check-bounds tests/sph/test_safety_and_platform.sph` terminates with exit code `1` on `test_null_deref_trap_panics` because raw pointer dereferencing inside `unsafe` triggers a hardware SEH `0xC0000005` fault instead of `longjmp` recovery in `sph_test_exec`. (Logged in `DEFECT_REGISTER.md` as `DEF-005`.)

---

## 5. Baseline Performance Measurements & Methodology Notes

Recorded in `benchmarks/results.json` and independently reproduced on `Intel Core i5-4210U @ 1.70 GHz` (Windows 10 x86_64, 2 warmup + 5 timed runs):

| Workload | `sphc -O3` (results.json / uncontended repro) | `gcc -O3 -s` (results.json / repro) | `rustc -O3` (results.json / repro) | `go build` (results.json / repro) | `php` (results.json) | `sphc` Binary |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **Fibonacci (`N=35`)** | `161.32 ms` / `205.22 ms` | `97.60 ms` / `132.25 ms` | `129.90 ms` / `170.33 ms` | `152.98 ms` / `204.65 ms` | `3,867.42 ms` | `37.0--46.5 KB` |
| **Matrix Multi (`200x200`)** | `61.61 ms` / `98.33 ms` | `18.02 ms` / `47.09 ms` | `21.08 ms` | `33.34 ms` | `772.48 ms` | `37.5--46.5 KB` |
| **String Concat (`50k`)** | `20.94 ms` | `21.05 ms` | `20.28 ms` | `22.83 ms` | `196.26 ms` | `37.0 KB` |
| **Heap Alloc (`1M items`)** | `22.06 ms` | `18.15 ms` | `22.85 ms` | `26.19 ms` | `812.99 ms` | `37.5 KB` |

**Baseline Benchmark Caveats (Addressed in Phase 6):**
1. `run_benchmarks.py` invokes `php` without explicit CLI JIT flags (`opcache.enable_cli=1`, `opcache.jit=1255`).
2. `matmul` uses wrapping 32-bit `i32` in `.sph`/`.c`/`.rs` (`-509789952`, UB in C) vs 64-bit `int` in Go/PHP (`158404000000`).
3. `alloc` is escape-elided by all four AOT compilers (`EscapeAnalysisPass` in `sphc`), measuring process startup (~15--18 ms on Windows) rather than raw heap throughput.
