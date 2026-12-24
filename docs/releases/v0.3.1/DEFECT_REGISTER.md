# SantientPHP v0.3.1 -- Engineering Defect Register

**Release Version:** `v0.3.1`  
**Date:** 2026-12-24  
**Scope:** Runtime Integrity, Compiler/Optimizer Correctness, Performance Engineering, Incremental Cache, Tooling & Release Hardening  

This register documents every defect uncovered and resolved across Phases 1 through 6 of the `v0.3.1` hardening cycle, along with remaining platform/external verification boundaries.

---

## 1. Runtime Integrity & Memory Safety Defects (`runtime/core/`, `runtime/compat/`)

| ID | Severity | Component / Location | Defect Description | Resolution & Verification |
| :--- | :--- | :--- | :--- | :--- |
| **DEF-3101** | **Critical** | `runtime/core/core.c` (`sph_arc_release`, `sph_arc_weak_release`) | Implicit-weak-reference race between strong `release` and `weak_release` risked use-after-free or double-free of control blocks under concurrent teardown. | Implemented implicit-weak-ref ownership protocol (`weak_count` initialized to 1, decremented on strong zero transition) plus underflow/corrupted-refcount traps. Verified in `Allocator v0.3` and `Concurrency Stress`. |
| **DEF-3102** | **High** | `runtime/core/core.c` (`sph_slab_free`, `sph_quarantine_flush`) | Double-free detection relied on non-atomic magic checks; shutdown/reset paths left deferred quarantine chunks unreleased; `sph_slab_trim_thread_cache` did not reclaim empty `current_chunk` blocks. | Added atomic CAS magic transition (`SPH_SLAB_MAGIC -> SPH_SLAB_FREED_MAGIC`), freed-history ring buffer, shutdown/reset `sph_quarantine_flush`, and `current_chunk` reclamation + `t_slab_exiting` TLS teardown sentinel. |
| **DEF-3103** | **High** | `runtime/core/core.c` (`sph_rc_alloc`, `sph_arc_alloc`, `sph_vec_*`, `sph_string_*`, `sph_buffer_*`, `sph_arena_alloc`) | Integer multiplication/addition overflows in allocation size computations and non-power-of-two/wrap hazards in `sph_arena_alloc` could underallocate buffers. | Added checked overflow guards across all core allocators, power-of-two alignment enforcement + wrap guard in `sph_arena_alloc`, and arena reset tail-chunk preservation. |
| **DEF-3104** | **High** | `runtime/core/core.c` (`sph_ffi_free`, `sph_mem_reset_stats`, `sph_alloc_profiled`) | `str_mru` cache could hold stale pointers across FFI frees; allocation profiler counters raced on concurrent allocations and lacked overflow bucket attribution. | Added `sph_str_cache_invalidate_ptr` inside `sph_ffi_free`, atomic stats counters + single-lock snapshot in `sph_collect_mem_stats_ex`, and full reset of profile sites and `str_mru` in `sph_mem_reset_stats`. |
| **DEF-3105** | **Critical** | `runtime/compat/compat.c`, `runtime/compat/compat.h` | `sph_value_clone_for_copy` missing in `sph_array_values` (causing double-free aliasing); `sph_to_raw_string` crashed on tagged values; signed UB on `i61` decode / `INT64_MIN % -1`; `"-0"` key and `next_int_key` overflow edge cases; unsafe tagged-pointer cast in `sph_get_or_vivify_array` triggered `SIGSEGV` when indexing `SPH_TAG_NULL`. | Added `char sso[16]` inline SSO (`SPH_VAL_STR_INLINE`) + `SPH_TAG_NULL`, branchless UB-free `i61` decode, `sph_dup_raw_string` across PDO/cURL callers, safe float-to-int, `sph_value_clone_for_copy`, `SPH_TAG_TOP_MASK` guard in `sph_get_or_vivify_array`, `SemanticAnalyzer` dynamic `AssignExpr` target propagation, and array boxing in `IRGenerator::boxToDynamic`. |

---

## 2. Compiler Correctness, Optimizer & IR Defects (`compiler/ir/`, `compiler/optimizer/`)

| ID | Severity | Component / Location | Defect Description | Resolution & Verification |
| :--- | :--- | :--- | :--- | :--- |
| **DEF-3106** | **High** | `compiler/ir/IRBasicBlock.{hpp,cpp}`, `IRFunction.{hpp,cpp}`, `IRVerifier.cpp`, `PassManager.cpp` | Direct IRBasicBlock mutations did not consistently invalidate `IRFunction` def-use caches; per-pass IR verification lacked pass-name attribution. | Auto-invalidated parent `m_defUseValid` on all `IRBasicBlock` mutators; added def-use count validation in `IRVerifier`; wired `--verify-each-pass` CLI flag across all compiler pipelines with pass-specific error reporting. |
| **DEF-3107** | **High** | `compiler/optimizer/LoopVectorizePass.cpp` | Vector loop header calculation (`limit`) overflowed at `INT32_MAX`/`INT64_MAX`, emitted invalid `CastInst` instead of `GetElementPtr` / entry-block allocas, and dropped scalar `< 4` `-0.0f` behavior. | Replaced bound with `vecGuard = limit >= 4` + `vecBound = limit - 4`, switched to `GetElementPtr` + entry-block allocas + unique `.vN` names. Verified with boundary & differential tests. |
| **DEF-3108** | **High** | `compiler/optimizer/BoundsCheckEliminationPass.cpp` | Range-check elimination did not strictly verify `condBr` condition polarity, permitted narrowing casts, accepted partial `Phi` edges, or protected against trampoline cycles. | Verified exact `idx < 0 || idx >= len` condition match, restricted to widening `i32`/`i64` casts, required all incoming `Phi` edges in bounds, and added cycle-safe `unwrapTrampoline`. |
| **DEF-3109** | **High** | `compiler/optimizer/TailCallPass.cpp` & `EscapeAnalysisPass.cpp` | Additive recursion rewrite did not reject side-effecting calls/`Store`/`Rc`/`Arc`; tail-call marker missed `SetJmp` / indirect / alloca arguments; `EscapeAnalysisPass` replaced `Box<T>` escaped through `Phi`/`Ret`. | Added strict side-effect/reachability/alloca guards in `TailCallPass` and rejected `Phi`/`Ret`-escaping `Box<T>` stack promotion in `EscapeAnalysisPass`. |
| **DEF-3110** | **Medium** | `compiler/optimizer/{GVNPass,ArcRcElisionPass,StoreToLoadForwardingPass,DeadStoreEliminationPass,CommonSubexpressionEliminationPass,StringConcatOptPass,SROAPass}.cpp` | Dynamic operands could be GVN/CSE-deduplicated erroneously; unmatched `RcRelease`/`ArcRelease` could over-elide retains; `StoreToLoadForwarding`/`DSE` lacked `SetJmp` barriers and strict `Type::isEqual` checks; `SROAPass` initially aliased `field 0, offset 8` raw copies. | Hardened all 6 passes with type equality, dynamic exclusions, `SetJmp` barriers, release stack flushing, and strict `(fieldIndex, byteOffset, type)` checks in `SROAPass`. Caught & fixed `Value Result` `-O1`/`-O2` parity test. |

---

## 3. Codegen, Incremental Cache & Developer Tooling Defects (`compiler/{codegen,cache,dap,lsp,lint,formatter,profiler}/`, `editors/vscode/`)

| ID | Severity | Component / Location | Defect Description | Resolution & Verification |
| :--- | :--- | :--- | :--- | :--- |
| **DEF-3111** | **High** | `compiler/cache/IncrementalCache.{hpp,cpp}`, `tools/sphc/main.cpp` | Cache keys omitted binary ABI fingerprints, `noPie`/`isGui`, and `sph.toml` `forceDynamic`; naive import scan missed transitive imports; writes lacked atomic temp-file promotion and `.meta` SHA-256 verification. | Added `compilerAbiTag` (`sphc` + `libsph_core.a`), full config key inputs, lexer-based transitive import hashing, `SPHCACHE1` `.meta` with IR + `.o` SHA-256 verification, atomic rename, LRU eviction (`512` entries / `128 MB`), and `SPH_CACHE_LOG=1`. |
| **DEF-3112** | **High** | `compiler/dap/DapServer.{hpp,cpp}`, `compiler/codegen/x86_64/X86_64CodeGen.{hpp,cpp}` | `DapServer` ignored `launch` args, did not compile `.sph` files with `-g`, mocked `stackTrace`/`variables`, skipped `*stopped` MI wait, lacked `evaluate`; `-g` assembly omitted DWARF CU/subprogram/variable DIEs. | Emitted DWARF v4 `.debug_abbrev` / `.debug_info` (COFF & ELF) for functions, parameters, and stack locals; wired `sphc build -g` compile-on-launch, complete MI2 sync/async readers, `stackTrace`, `variables`, `evaluate`, and multi-file breakpoint management. Verified end-to-end against live `gdb 17.1`. |
| **DEF-3113** | **Medium** | `compiler/lsp/LspServer.{hpp,cpp}`, `compiler/lint/LintEngine.cpp`, `compiler/formatter/Formatter.cpp`, `editors/vscode/src/extension.ts` | `LspServer` lacked `workspace/didChangeWatchedFiles`, used substring scans in `references`, inserted `_` before `let` in `L001` codeAction, lacked `L002` edits, only scanned top-level stmts in `inlayHint`; `Formatter` unbalanced `(` vs `)`; `LintEngine` false-positived `$_`, float `NaN` `x != x`, nested mutations, and lacked inline suppressions; VS Code registered a duplicate on-disk formatter. | Implemented lexer-backed scope-aware `references`, AST-cached handlers, valid `L001`/`L002` quick-fix edits, recursive nested `inlayHint`, balanced paren indent in `Formatter`, `$_`/NaN/`// sphc-lint-ignore(...)` handling in `LintEngine`, and unified VS Code formatting + `DebugConfigurationProvider`. |
| **DEF-3114** | **Low** | `compiler/profiler/CompileProfiler.cpp`, `tools/sphc/main.cpp` | Chrome Trace JSON lacked `"ph": "M"` process/thread metadata events; `sph.toml` dynamic mode only applied when source path was omitted; `--profile-time` / `--trace-out=` were ignored on `build`. | Emitted `"ph": "M"` metadata records in Chrome Trace output, applied `sph.toml` `isDynamicMode()` whenever CLI `--mode` is omitted, and wired `--profile-time` / `--trace-out=` into `build`. |

---

## 4. Known Boundaries & External Verification Scope

| ID | Category | Description | Status / Mitigation |
| :--- | :--- | :--- | :--- |
| **LIM-3101** | **CI Sanitizer Execution** | `ASan+UBSan+LSan`, `TSan`, `--backend=llvm` Linux/macOS execution, and `gcovr` coverage require Linux/macOS runners (not available on the Windows MinGW host). | `.github/workflows/ci.yml` configures all 3 jobs including `sph_tests`, `sphc test tests/sph`, `sphc build -O3 --verify-each-pass`, `sph_diff_fuzz`, `sph_fuzz_lp`, and `Allocator v0.3` TSan checks on GitHub Actions. |
| **LIM-3102** | **Plaintext Transport** | Built-in `libsph_net` HTTP/WebSocket servers remain plaintext; production deployments require a TLS-terminating reverse proxy (`nginx`, `Caddy`). | Documented in `README.md` and `SECURITY.md`. |
| **LIM-3103** | **LLVM / AArch64 Host Toolchain** | `--backend=llvm` compilation and ARM64 targets invoke external `clang`. | Verified cross-platform emitter paths in `Backend Parity` tests and CI macOS/Linux jobs. |

