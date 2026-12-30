# SantientPHP Public Roadmap

This roadmap tracks major compiler, runtime, standard library, and ecosystem milestones for **SantientPHP (`sphc`)**.

> **Want to contribute?** Check out our [`good first issue`](https://github.com/Moodlood/santientphp/issues?q=is%3Aissue+is%3Aopen+label%3A%22good+first+issue%22) tasks and [CONTRIBUTING.md](CONTRIBUTING.md).

---

## v0.3.5 (Current Release) -- Pre-v0.4 Completeness, Codegen Parity & Security Hardening

- Compiler & Optimizer completeness: unsigned integer arithmetic/comparison/cast codegen and constant folding across `X86_64CodeGen`, `LLVMEmitter`, and `ConstantFoldingPass`; `LLVMEmitter` aggregate ABI (`sret`/by-value `memcpy`); `IRFunction` lifetime-safe dominance invalidation; thread-safe linker tool cache; complete `ImportResolver` stdlib discovery; checked integer/float literal parsing (`E0200`); extended `BorrowChecker` coverage for class methods, `try`/`foreach`/`defer`, and local reference return prevention (`E0597`)
- Runtime, Async & Networking hardening: self-append UAF/realloc aliasing fixes in `sph_string_append*`; thread-exit hazard pin locking in slab validation; cross-thread `memory_limit` & live-byte accounting; default-off SSRF guard (`allow_url_fopen = Off` in `sph.ini` + `sph_file_read`); POSIX socket HTTP client integrated into `sph_curl_exec` (returning `false` and `http_code = 0` on transport errors without downgrading HTTPS); `async.c` TLS event-loop isolation and guarded POSIX fiber stacks; iterative `WSAPoll`/`poll` HTTP & WebSocket framing hardening; `Compat` handle provenance registry; `gui_webview.c` `HMODULE` leak fix returning `NULL` cleanly (WebView browser engine deferred beyond v0.3)
- Stdlib, CLI & Packaging alignment: synced `stdlib/async.sph` and `stdlib/fs.sph` with `stdlib/std/`; wired `IniConfig` options cleanly into `sphc` & `sphc doctor --config=`; hardened `PackageManager::generateLockfile` / `verifyLockfile` and LSP URI percent-decoding

## v0.3.4 -- Configuration, Memory Telemetry, Optimizer Speed & Tooling

- Active `sph.ini` compiler/runtime configuration engine (`compiler/config/IniConfig`), CLI flags (`--config=`, `--memory-limit=`, `--no-color`), `sphc doctor` config validation, and runtime soft `memory_limit` enforcement via `sph_runtime_configure_limits` / `SPH_MEMORY_LIMIT`
- Fixed `IRGenerator` canonical `ClassType` method resolution and `FunctionInliningPass` return-value substitution; added CFG-fingerprinted thread-local dominance/loop cache (`Dominance.hpp`), pre-inlining `GlobalDCEPass`, wrap-safe affine loop closed-form folding, and 2-wide `i64x2` SIMD auto-vectorization + x86-64/LLVM parity
- Owner TLS slab page cache bypassing `sph_chunk_dir_pin_slab_ptr`, power-of-2 bitmask offset decoding, retired-thread memory statistics accounting, and zero-waste `std/json.sph` (`JsonEdgeBuf`, reusable parser scratch stack, pre-sized `stringify()`, RFC 8259 `json_escape`)
- Block-strided SHA-256 + `sph_sha256_secure_zero`, HMAC-SHA256 + constant-time hex verification (`std/crypto.sph`), 64 KB streaming lockfile hashing with symlink containment, LSP parent-walk `stdlib/` discovery + cross-file inlay hints + `E0300` auto-import quick-fixes, DAP container summaries, and single-file minified VS Code extension bundling (`esbuild`)

---

## v0.3.3 -- Footprint, Performance, Security & Developer Tooling

- Eliminated 405 KB of static `.data` profiler bloat via lazy heap initialization (`g_func_prof_stats`, `g_func_trace_events`) and dynamic `dbghelp.dll` loading, cutting minimal Windows PE console executable size from ~486 KB to < 80 KB
- Added lock-free 64 KB Slab Chunk Provenance Directory with hazard-pinned lookup (`sph_chunk_dir_pin_slab_ptr`), zero-lock fast-path for `sph_alloc`/`sph_free`/`sph_mem_validate_ptr`, and multi-byte TLS MRU string append fast-path
- Added post-optimization `GlobalDCEPass` for executable targets, per-function fixed-point convergence tracking in `PassManager`, and a zero-lexer raw-byte transitive import scanner in `IncrementalCache`
- Upgraded `LinearScanAllocator` and `X86_64CodeGen` with scalar `f32`/`f64` XMM register allocation, inline SSE2 `f32x4`/`f64x2` intrinsics (`splat`, `div`, `sqrt`, `min`, `max`, `abs`, `dot`), general multi-block self-TCO loopification, and non-negative `i64` induction strength reduction
- Hardened constant-time `crypto_timingsafe_eq` / `crypto_constant_time_eq`, longest-prefix symlink containment (`sph_path_resolve_within_root` and `PackageManager`), fail-closed CSPRNG (`sph_crypto_random_bytes`), and extended protocol/manifest/lockfile fuzzing in `sph_fuzz_lp`
- Assigned structured `E0xxx` diagnostic codes across lexer, parser, semantic, and borrow-checker passes, added GDB MI2 compound variable expansion (`-var-create` / `-var-list-children`) in `sphc dap`, and enabled cross-file LSP hover and diagnostic code publishing

## v0.3.0 -- v0.3.2 -- Hardening, Sanitizer Gates & Multi-Platform CI

- Zero-atomic TLS slab allocator fast-path, slab-backed `Rc<T>`/`Arc<T>`/`Weak<T>`, empty chunk OS reclamation, 64-bit overflow-checked headers, CSPRNG heap cookies, and lock-free MSB-tagged dynamic `SphValue`
- Shell-free `Process::run` (`CreateProcessW`/`execvp`) subprocess spawning, PE ASLR/DEP/NX + ELF PIE/RELRO/NX hardening, CSPRNG-seeded SipHash-2-4 runtime maps, HTTP/WebSocket CRLF + Slowloris hardening, and offline Ed25519 + SemVer `sph.lock` verification
- SPHIR $O(N)$ def-use index, `BoundsCheckEliminationPass`, `GVNPass`, `StringConcatOptPass`, `ArcRcElisionPass`, `LoopVectorizePass`, `X86_64CodeGen` shrink-wrapping, internal 6-GPR `fastcc`, SIB `[base + idx*scale + disp]` folding, and `.sph_cache` incremental `.sphir`/`.o` builds
- Developer tooling: `sphc lint` (`L001`-`L008`, SARIF/JSON), `sphc profile` (`--profile-time`/`--profile-mem`, Chrome Trace), `sphc dap` (GDB MI2), LSP `references`/`codeAction`/`inlayHint`/`formatting`, and VS Code extension `0.3.0`
- Standard library fixes (`DEF-022` fixed-Huffman DEFLATE and `DEF-023` BMP/TGA/PNG & JSON) with full `tests/sph` pass and CI LeakSanitizer (`detect_leaks=1`) + coverage

---

## v0.4.0 -- Platform Parity, Native AArch64 & Package Registry

### 1. macOS Native Cocoa / Metal GUI Backend
- Implement `runtime/gui/gui_macos.m` using AppKit (`NSWindow`, `NSButton`, `NSTextField`) and Metal/CoreGraphics framebuffer presentation with zero third-party GUI frameworks.
- Expose unified `std/gui.sph` controls across Windows Win32, Linux X11/GLX, and macOS Cocoa.
- Enable macOS ARM64 (`macos-latest`) build, test, and GUI smoke matrix in `.github/workflows/ci.yml`.

### 2. Native `AArch64` Direct Code Generator
- Add `compiler/codegen/aarch64/AArch64CodeGen` implementing AAPCS64 calling conventions for Apple Silicon (`aarch64-apple-darwin`) and Linux ARM64 (`aarch64-unknown-linux-gnu`) alongside `LLVMEmitter`.
- Extend `sph_diff_fuzz` and backend parity tests to validate ARM64 instruction selection against x86_64.

### 3. Hosted Package Registry & WebAssembly Compilation Target (`--target wasm32-wasi`)
- Hosted registry search/publish commands (`sphc pkg search`, `sphc pkg publish`) paired with SemVer + Ed25519 trust stores.
- Direct `.wasm` WASI emission from verified SPHIR for browser and edge runtimes.

---

## v0.5.0 -- Generics Specialization & Async Ecosystem (Exploratory)

- Full monomorphization and trait/interface dispatch optimizations across generic containers (`Vec<T>`, `HashMap<K, V>`, `Channel<T>`)
- Structured concurrency (`TaskGroup`), work-stealing async executor, and TLS/HTTPS client/server primitives
