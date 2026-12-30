# Changelog

All notable changes to SantientPHP are documented in this file.
For pre-0.3.5 release notes and defect registers, see `docs/releases/`.

## [0.3.5] - 2026-12-29

Pre-v0.4 hardening, compiler/runtime correctness, and release-readiness baseline on `v0.3.x` (no new major features; no Git release tag per repository patch policy).

### Compiler, Optimizer, and Code Generation
- Fixed CFG fingerprint ABA collisions and stale dominance caches by adding monotonic `IRFunction` instance IDs and destructor cache invalidation (`IRFunction`, `Dominance`).
- Fixed `i32`/`u8`/`u16`/`u32` wraparound arithmetic, unsigned `Div`/`Mod`/`ShiftRight`/comparison folding, and unsigned/narrow float casts in `ConstantFoldingPass`.
- Prevented unsafe aliasing in `StringConcatOptPass` (`s = s . s`) and hoisted generated `AllocaInst`s into function entry blocks.
- Moved `LoopVectorizePass` and `FunctionInliningPass` static label counters to instance members and synchronized host linker tool discovery (`Linker`).
- Excluded `sret`/aggregate values from integer GPR allocation (`LinearScanAllocator`), moved codegen label counters to instance state, and fixed unsigned div/mod/shift/comparison, float branch conditions, `-0.0 as bool`, and 64-bit `println` dispatch (`u64`/`usize`) in `X86_64CodeGen`, `LLVMEmitter`, and `IRInterpreter`.
- Added `sret`/aggregate `memcpy` ABI, `#0 { returns_twice }` on `@sph_setjmp`, valid `bool` casts, `SPH_VERSION_STRING` DWARF producer metadata, and full predeclared runtime symbol tracking in `LLVMEmitter`.
- Fixed `IRGenerator` 64-bit `IntegerLiteralExpr` width preservation (`> INT32_MAX` / `< INT32_MIN`), default float/aggregate returns, and `sph_exception_frame` stack slot size (`44 x i64` = 352 bytes >= `sizeof(sph_exception_frame)`).

### Frontend, Borrow Checker, and Tooling
- Centralized stdlib and import path discovery in `ImportResolver` across workspace, `include_path`, executable-relative paths, `SPH_HOME`, and OS install directories (`Parser`, `IncrementalCache`, `Doctor`, `LspServer`).
- Added checked 64-bit integer and IEEE-754 float literal parsing (`E0200` on overflow) in `Parser`.
- Extended `BorrowChecker` to `ClassDecl` methods, `ForeachStmt`/`TryStmt`/`DeferStmt`/`EchoStmt`/`ThrowStmt`, deref/member root extraction, local reference return (`E0597`), and per-point `unsafe` tracking.
- Fixed `IniConfig` `allow_url_fopen`, `runtime_source` (string path), `winhttp_enabled`, `winsqlite3_enabled`, strict boolean validation, and `/etc/santientphp/sph.ini` fallback.
- Made `PackageManager` `generateLockfile` and `verifyLockfile` fail-closed across all dependencies and 64-hex SHA-256 digests, separated git options with `--`, and fixed `ProjectTemplate::GUI`.
- Added URL percent-decoding and dynamic-mode manifest inheritance in `LspServer`, replaced shell invocation in `Doctor` with `Process::run`, and rejected unknown `sphc` CLI flags cleanly (exit 1).

### Core Runtime, Async, Networking, Compat, and GUI
- Fixed `sph_string_append`/`sph_string_append_len` self-append aliasing across `realloc`, invalid Unicode code point substitution (`U+FFFD`), `[CORE-02]` locked chunk-directory hazard pins, atomic cross-thread memory/quarantine counters, cached Win32 CSPRNG handles, `O_CLOEXEC`, Chrome Trace JSON escaping, and Win64 callee-saved register preservation (`rdi`/`rsi`) in `SPH_TEST_SETJMP`/`sph_setjmp`.
- Added `allow_url_fopen` gate (`Off` by default in `sph.ini`, configurable via `SPH_ALLOW_URL_FOPEN` or compiler ini defaults) and overflow-safe `_fstat64`/`fstat` in `sph_file_read`.
- Fixed Win32 `/` and `C:/` root containment, DOS reserved device rejection, and Ed25519 non-canonical coordinate/sign decoding and shift UB (`ed25519.h`).
- Made event loops and coroutine pointers thread-local (`SPH_TLS`) in `async.c`, fixed `[ASYNC-01]`/`[ASYNC-02]` lost wakeups and main-thread await pumping with condition variables, guarded POSIX fiber stacks (`mmap` + `mprotect`), and synchronized cancellation token binding.
- Fixed HTTP response/request framing, smuggling rejection (`Transfer-Encoding`, bad version, embedded NUL, `\r\n\r\n` header injection), `EPOLL_CLOEXEC`, `FD_CLOEXEC`/`MSG_NOSIGNAL`/`SO_NOSIGPIPE`, `WSAPoll`/`poll` migration, and WebSocket `Sec-WebSocket-Accept` verification, iterative ping handling, fragmented message reassembly, UTF-8 checks, and `leftover` handshake buffering (`runtime/net`).
- Added a 16-shard handle provenance registry protecting `sph_array`/`sph_object`/`sph_pdo`/`sph_curl_handle`, fixed `sph_php_implode` O(n) / overflow checks and `sph_sqlite_ensure_loaded` atomic initialization, and updated `sph_curl_exec` to return `false` (`http_code = 0`) on transport failure while supporting POSIX `http://` via `libsph_net` without downgrading HTTPS.
- Fixed `gui_canvas` overflow/lighting bounds, `gui_audio` atomic CS init and close ordering, Win32 dialog filters/event handlers, X11 child cleanup, and `gui_webview.c` `WebView2Loader.dll` module handle leak (cleanly returning `NULL` when unsupported in v0.3).
- Synchronized `stdlib/async.sph` and `stdlib/fs.sph` with `stdlib/std/` and bumped all active `0.3.5` version references across `VERSION`, `sph.toml`, `sph.ini*`, `editors/vscode`, `ROADMAP.md`, `README.md`, and packaging scripts.

## [0.3.4] - Previous v0.3 Baseline
- See [v0.3.4 Defect Register](docs/releases/v0.3.4/DEFECT_REGISTER.md) and [v0.3.4 Security Verification](docs/releases/v0.3.4/SECURITY_VERIFICATION.md).

## [0.3.2] / [0.3.1] / [0.3.0]
- See `docs/releases/v0.3.2/`, `docs/releases/v0.3.1/`, and `docs/releases/v0.3.0/`.

