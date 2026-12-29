# SantientPHP v0.3.4 -- Defect Register & Verification Ledger

**Document Status:** Release Hardening Ledger  
**Release:** SantientPHP v0.3.4  
**Date:** 2026-12-29  
**Baseline:** `v0.3.3` -> `v0.3.4`

---

## 1. Defects & Bottlenecks Identified & Resolved During v0.3.4

| ID | Area | Severity | Root Cause | Resolution | Verification |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **DEF-034-01** | `IRGenerator` & `FunctionInliningPass` | P0 (Critical) | When an expression (such as `Result<JsonDoc, JsonError>.unwrap()`) carried an earlier `ClassType` snapshot whose `m_methods` map was empty (`methods=0`), `IRGenerator::visit(MethodCallExpr)` emitted a `CallInst` typed `void`; `FunctionInliningPass` then skipped replacing uses of `%call` (`isVoid=1`) before deleting the call, triggering `IRVerifier` cross-function `<null-parent>` errors at `-O3 --verify-each-pass` (`cmdProfile`). | Added `m_types` canonical `ClassType` lookup (plus `IRModule::getFunction` / inferred type fallbacks) in `IRGenerator::visit(MethodCallExpr)` and `emitDropForValue`, updated `FunctionInliningPass` to replace uses whenever `returnValue` exists and abort inlining if any live use has no `returnValue`, and enriched `IRVerifier` cross-function diagnostics. | `sphc profile --profile-time -O3 --verify-each-pass benchmarks/json_serde/json_serde.sph`, `Optimizer v0.3.4`, `sph_diff_fuzz` (`250` + `15` native) passing |
| **DEF-034-02** | `sph.ini` & Runtime `memory_limit` | P1 (High) | `sph.ini`, `sph.ini-development`, and `sph.ini-production` were parsed by no compiler engine, `--memory-limit` / `SPH_MEMORY_LIMIT` were unimplemented, and `sphc` binaries did not enforce soft heap ceilings. | Added `compiler/config/IniConfig.{hpp,cpp}`, CLI `--config=`, `--memory-limit=`, `--no-color`, baked `sph_runtime_configure_limits` call in `@main`, runtime `SPH_MEMORY_LIMIT` / `SPH_ARENA_INITIAL_MB` startup overrides, committed chunk/large/arena enforcement in `runtime/core/core.c`, and cache-key integration in `IncrementalCache`. | `Config v0.3.4` (`17` assertions), `Runtime v0.3.4` (`15` assertions), `sphc doctor` exit 0 |
| **DEF-034-03** | Optimizer Latency & Dominance Rebuilds | P1 (High) | Optimization passes rebuilt `DominatorTree` and natural loop forests on every pass invocation without CFG validation caching, while `FunctionInliningPass` ran before `GlobalDCEPass`, spiking Release `-O3` compile times on stdlib-heavy programs (`Collections` ~7.88s, `HashMap` ~6.57s, `json_serde` ~5.83s). | Added self-verifying CFG-fingerprinted TLS caching (`getCachedDominatorTree`, `getCachedNaturalLoops`, `clearCachedDominance`) across loop/GVN/BCE passes and scheduled pre-inlining `GlobalDCEPass` at `O1`/`O2`/`Os`/`Oz`/`O3`. | `Optimizer v0.3.4` passing; Release `-O3` cold compiles: `Collections` `706.32 ms`, `HashMap` `810.09 ms`, `json_serde` `5,021.43 ms` (`Optimizer` `594.16 ms`) |
| **DEF-034-04** | `std/json.sph` & Slab Fast-Path Overhead | P1 (High) | `JsonDoc` allocated three separate `List<i64>` buffers per parsed node plus recursive temporary `List` allocations (`json_serde` hit `140,000` heap allocations), while owner-local slab frees called `sph_chunk_dir_pin_slab_ptr` and atomic stats updates. | Replaced triple edge lists with packed `JsonEdgeBuf`, added reusable scratch stack and pre-sized `stringify()` + full RFC 8259 `json_escape` in `std/json.sph`, and added TLS `SPH_OWNED_PAGE_SLOTS` fast-path + non-atomic owner counters with thread-retirement accounting in `runtime/core/core.c`. | `json_serde` dropped from `140,000` to `30,000` allocations (`0` leaked bytes); `Heap Alloc (Live 1M)` sped up from `489.89 ms` to `186.82 ms`; `test_stdlib_v032.sph` & `test_image_wav_json.sph` passing |
| **DEF-034-05** | SHA-256 Zeroization & Lockfile Hashing | P0/P1 | `sph_sha256_final` did not scrub working schedules/context bytes, `std/crypto.sph` lacked HMAC-SHA256 + constant-time verify, and `Lockfile.cpp` loaded entire artifacts without streaming or symlink escape rejection. | Added 64-byte block-strided `sph_sha256_update`, `sph_sha256_secure_zero` with compiler memory barrier, `sph_hmac_sha256_*` / `sph_crypto_hmac_sha256_verify`, and 64 KB streaming `computeFileSha256` + symlink containment check in `Lockfile.cpp`. | `Security v0.3.4` (`54` assertions across FIPS 180-4, RFC 4231 HMAC-SHA256, and escaping symlink rejection), `test_stdlib_v034_hmac_and_json_escape` passing |
| **DEF-034-06** | LSP URI Path & Cross-File Tooling | P1 (High) | `LspServer::getOrParseProgram` passed raw `file:///` URIs to `SourceManager::addSource`, breaking relative import resolution during inlay hints/hover/signatureHelp and missing parent `stdlib/` discovery. | Normalized `file://` URIs via `uriToFilesystemPath` across `getOrParseProgram` / lex helpers, walked up parent directories + `SPH_HOME` for `stdlib/`, extended cross-file `inlayHint` return maps, added `E0300` stdlib auto-import code actions, added DAP container `len`/`cap` previews, and bundled `editors/vscode` with `esbuild`. | `LSP v0.3.4` (`12` assertions), `DAP v0.3.4` (`5` assertions), `npm --prefix editors/vscode run compile` (`out/extension.js` `355.5 kb`) passing |

---

## 2. Verification Summary (`v0.3.4` Release Gates)

- **Release C++ Suite (`build_rel/bin/sph_tests.exe`):** `6,814` passed, `0` failed.
- **Native `.sph` Suite (`sphc test tests/sph`):** `19` passed, `0` failed (`1` intentionally `#[ignore]`d test case).
- **Lexer/Parser Fuzzing (`sph_fuzz_lp`):** `5,000` synthetic iterations, `0` crashes.
- **Differential & Native Fuzzing (`sph_diff_fuzz`):** `250/250` IR/VerifyEachPass/CodeGen iterations + `15/15` `-O0` vs `-O3` native checks matched.
- **PE Security & Binary Size:** `sphc.exe` and `hello -O2 --no-cache` (`96,768` bytes = `94.5 KB`) verified with `DYNAMIC_BASE` (`ASLR`) and `NX_COMPAT` (`DEP/NX`).
- **Git Tag Policy:** Per repository rules (`AGENTS.md`), no `git tag` or GitHub Release is created for patch release `v0.3.4`.

