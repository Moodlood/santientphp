# SantientPHP v0.3.2 — Defect Register & Verification Ledger

**Document Status:** Release Hardening Ledger  
**Release:** SantientPHP v0.3.2  
**Date:** 2026-12-27  
**Baseline:** `v0.3.1` -> `v0.3.2`

---

## 1. Defects Identified & Resolved During v0.3.2 Hardening

| ID | Area | Severity | Root Cause | Resolution | Verification |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **DEF-032-01** | Runtime Async (`async.c`) | P0 (Critical) | Win32 event loop `InitializeCriticalSection` race (`0->1->2` spin missing) and unguarded `waiting_fibers` mutation | Added atomic CAS init guard (`sph_event_loop_lock_enter`), locked waiter queue access, and added `sph_event_loop_shutdown()` cleanup | `Allocator v0.3.2` & `Concurrency Stress` passing |
| **DEF-032-02** | Runtime Core (`core.c`) | P0 (Critical) | Missing aligned large-block offset recovery (`sph_alloc_aligned`), weak `Rc`/`Arc`/`Weak` overflow/underflow checks, and thread-local `freed_history` masking reused live addresses allocated on other threads | Added `sph_alloc_aligned`, `Rc`/`Arc` saturation & underflow traps, `sph_runtime_shutdown_cleanup()`, and ordered `sph_alloc_registry_contains(ptr)` before `is_in_freed_history(ptr)` in `sph_free` and `sph_mem_validate_ptr` | `Allocator v0.3.2`, `Slab` (`406/406`), and `Memory Safety` (`4/4`) passing |
| **DEF-032-03** | IR Verifier & Constant Folding | P0 (Critical) | `IRVerifier` missed branch target/cast type checks; `ConstantFoldingPass` allowed signed integer overflow UB, `INT_MIN/-1`, non-finite float casts, and dangling `PhiInst` predecessors on folded `CondBr` | Strengthened `IRVerifier` CFG/type checks; added two's-complement wrap arithmetic, division/cast guards, and `removeIncomingFrom` on untaken `PhiInst`s; enabled `--verify-each-pass` by default in `#ifndef NDEBUG` | `Optimizer` (`127/127`), `v0.3.2 Optimizer`, `Backend Parity` (`20/20`), and `sph_diff_fuzz` (`200/200` + `16/16`) passing |
| **DEF-032-04** | Memory Profiler (`core.c`) | P1 (High) | `sph_string`, `Vec`, `ByteBuffer`, and `Arena` `malloc`/`realloc`/`calloc`/`free` paths bypassed slab allocation counters, causing false zero-allocation profiles | Unified instrumentation via `sph_aux_account_alloc`/`free` inside `sph_get_mem_stats_ex`, added TLS call-stack profiler (`--profile-funcs`), and nested `CompileProfiler` stages | `Profiler` (`4/4`), `strings.sph` (`11` allocs / `131008` B), `json_serde.sph` (`140000` allocs) |
| **DEF-032-05** | HTTP / WebSocket / FS / Pkg Security | P0/P1 | HTTP server lacked `Content-Length` framing and smuggling checks; WS lacked full RFC 6455 header/unmasked/control checks and mid-frame timeout; `sph_file_read` initially blocked `http://`/`mock://` URL hooks when ADS `:` check ran too early; `Lockfile`/`Manifest` allowed malformed inputs and source substitution | Implemented `sph_http_validate_request`, `sph_ws_validate_frame_header` + timed `recv`, `sph_path_is_within_root` (preserving URL hook reads before filesystem ADS checks), strict `Manifest` parsing, and lockfile substitution/duplicate checks | `Security` (`12/12`), `Package` (`11/11`), `Manifest` (`5/5`), `PHP Compat` (`7/7`), `php_db_http` passing |
| **DEF-032-06** | DAP / DWARF / LSP Tooling | P1 (High) | DAP lacked conditional/hitCount breakpoints, `pause`, and `-O1+` variable warnings; `X86_64CodeGen` omitted callee-save `.cfi_offset` directives; LSP `publishDiagnostics` passed `file:///` URI instead of filesystem path for relative imports and lacked incremental sync + `workspace/symbol` | Added DAP `condition`/`hitCondition`/`pause`/`-O1+` diagnostics, `.cfi_offset` emission, LSP `TextDocumentSyncKind::Incremental` (`2`), `workspace/symbol`, import-aware completion with error recovery, and `uriToFilesystemPath` normalization in `publishDiagnostics` | `DAP` (`1/1`), `DWARF` (`4/4`), `LSP` (`14/14`), VS Code `tsc` passing |

---

## 2. Known Limitations & Non-Goals (Documented by Design)

1. **Reference Counting Cycles:** `Rc<T>` and `Arc<T>` require `Weak<T>` back-references to break strong reference cycles; a tracing cycle collector is outside v0.3.x scope.
2. **Tier-2 Targets & Sanitizers:** Windows MSYS2/MinGW hosts do not execute Linux/macOS runtime binaries natively (`ASan`/`UBSan`/`TSan` Linux suites and `macOS ARM64` run in GitHub Actions CI).
3. **PE `/DYNAMICBASE` & `/HIGH-ENTROPY-VA`:** Verified locally on Windows via `objdump -p`; ELF `PIE`/`RELRO`/`NX` and Mach-O `PIE` flags are enforced via CI workflows.

