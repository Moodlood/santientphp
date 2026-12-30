# SantientPHP v0.3.5 Defect Register & Audit Closure

**Release Version:** `0.3.5` (patch hardening baseline; no Git tag created per `AGENTS.md`)
**Baseline Audited:** `v0.3.4` -> `v0.3.5`
**Status:** Closed (`0` open defects for the `v0.3.x` baseline)

---

## 1. Approved Policy Decisions Implemented

| Decision | Resolution | Files Affected |
|---|---|---|
| **Version Bump** | Bumped `0.3.4` -> `0.3.5` consistently across `VERSION`, `sph.toml`, `sph.ini*`, `editors/vscode/package*.json`, `tools/verify_install.*`, `ROADMAP.md`, `README.md`, `.github/workflows/release.yml`, `tools/package_release.ps1` without creating a Git tag. | Version configs & installers |
| **`sph_curl_exec` & `allow_url_fopen`** | `sph_curl_exec` returns `false` (`sph_value_create_bool(0)`) with `http_code = 0` on transport failure, uses `sph_http_raw_request` on both WinHTTP (HTTP+HTTPS) and POSIX `libsph_net` sockets (`http://` only, never downgrading HTTPS), and distinguishes transport errors from 4xx/5xx HTTP status codes. `sph_file_read` remote URL access is disabled by default (`allow_url_fopen = Off`). | `runtime/compat/compat.c`, `runtime/net/net.c`, `runtime/core/core.{h,c}`, `compiler/config/IniConfig.{hpp,cpp}`, `tools/sphc/main.cpp` |
| **WebView Stub (`v0.3.x`)** | Fixed `WebView2Loader.dll` `HMODULE` leak (`FreeLibrary` when probed), ensured `sph_webview_create` returns `NULL` cleanly without retaining a browser engine, and documented the `v0.3.x` limitation. | `runtime/gui/gui_webview.c`, `docs/platform_matrix.md`, `docs/standard_library/modules.md` |

---

## 2. Resolved Defects by Subsystem

### 2.1 Compiler, Optimizer & Codegen (`DEF-035-01` .. `DEF-035-10`)
- **DEF-035-01 (CFG Fingerprint ABA / Dominance Cache):** Added monotonic `IRFunction::m_instanceId`, mixed into `Dominance::compute`, and called `invalidateCachedDominanceFor(*this)` in `~IRFunction()`.
- **DEF-035-02 (Constant Folding Widths & Unsigned Ops):** Fixed `wrapIntResult` (`u8`/`u16`/`u32`/`i32`), added unsigned `Div`/`Mod`/`ShiftRight`/comparison folding, and handled width-truncated / unsigned float casts in `ConstantFoldingPass`.
- **DEF-035-03 (`StringConcatOptPass` Aliasing & Stack Hoisting):** Rejected self-append `s = s . s` aliasing on `sph_string_append_len` and hoisted synthetic `AllocaInst`s into function entry blocks.
- **DEF-035-04 (Thread-Safety in Passes & Linker):** Replaced static counters in `LoopVectorizePass` and `FunctionInliningPass` with instance fields and guarded Linker tool discovery with `s_hostToolMutex`.
- **DEF-035-05 (`X86_64CodeGen` / `LSRA` Parity):** Excluded aggregate/struct `sret` types from integer GPR allocation (`LinearScanAllocator`), converted label counters to instance fields, fixed unsigned `Div`/`Mod`/`ShiftRight`/comparisons, float branches, and `-0.0 as bool` in `X86_64CodeGen`.
- **DEF-035-06 (`LLVMEmitter` ABI & Runtime Symbols):** Added `sret`/aggregate `memcpy` ABI, `#0 { returns_twice }` on `@sph_setjmp`, unsigned `udiv`/`urem`/`icmp ult..uge`/`lshr`/`uitofp`/`fptoui`, valid `bool` casts, `SPH_VERSION_STRING` DWARF producer, and synchronized predeclared runtime symbol sets.
- **DEF-035-07 (`println` 64-Bit Unsigned Truncation):** Updated `println` lowering in `X86_64CodeGen`, `LLVMEmitter`, and `IRInterpreter` to route `u64` and `usize` to `sph_println_i64` rather than truncating to `i32`.
- **DEF-035-08 (`IntegerLiteralExpr` >32-Bit Width Loss):** Updated `IRGenerator::visit(IntegerLiteralExpr&)` so literals outside signed `int32_t` range receive `Type::getI64()`.
- **DEF-035-09 (Exception Frame Stack Allocation Size):** Increased `IRGenerator` `sph_exception_frame` stack `AllocaInst` to `44 x i64` (`352` bytes >= `336`-byte `sph_exception_frame`) and enforced compile-time `_Static_assert` in `compat.h`.
- **DEF-035-10 (Win64 `sph_setjmp` / `sph_test_setjmp` Clobbering Under `-O3`):** Saved and restored Win64 non-volatile `rdi` and `rsi` registers alongside `rbx, rbp, rsp, r12..r15, xmm6..xmm15` in `runtime/compat/compat.c` and `runtime/core/core.c` (`SPH_TEST_SETJMP`).

### 2.2 Frontend, Borrow Checker & Tooling (`DEF-035-11` .. `DEF-035-16`)
- **DEF-035-11 (Parser Literal Overflow):** Added `parseIntChecked`/`parseFloatChecked` emitting `E0200` on out-of-range numeric literals.
- **DEF-035-12 (Centralized Import Discovery):** Added `ImportResolver` and wired it across `Parser`, `IncrementalCache`, `Doctor`, and `LspServer`.
- **DEF-035-13 (BorrowChecker Traversal Gaps):** Extended `BorrowChecker` to `ClassDecl` methods, `ForeachStmt`/`TryStmt`/`DeferStmt`/`EchoStmt`/`ThrowStmt`, `extractRootVarName`, local reference return (`E0597`), and per-point `inUnsafe` tracking.
- **DEF-035-14 (`IniConfig` Parsing):** Added `allow_url_fopen`, fixed `runtime_source` as a string path (`std::optional<std::string>`), added `winhttp_enabled`/`winsqlite3_enabled`, strict boolean validation, and `/etc/santientphp/sph.ini` fallback.
- **DEF-035-15 (Lockfile & PackageManager Hardening):** Enforced fail-closed `generateLockfile`/`verifyLockfile` validation for all `sph.toml` dependencies and 64-hex SHA-256 checksums, `--` before git URLs, and valid `ProjectTemplate::GUI`.
- **DEF-035-16 (CLI/LSP/Doctor/CI Completeness):** Added URI percent-decoding in `LspServer`, replaced `popen`/`system` in `Doctor` with shell-free `Process::run`, made `sphc` exit non-zero on unknown flags, updated ABI cache keys with all runtime archives + `allow_url_fopen`, added `sph_fuzz_lp` to CI, and synchronized `stdlib/{async,fs}.sph` with `stdlib/std/`.

### 2.3 Runtime, Async, Networking, Compat & GUI (`DEF-035-17` .. `DEF-035-23`)
- **DEF-035-17 (String Aliasing & UTF-8):** Fixed `sph_string_append`/`sph_string_append_len` overlapping slice aliasing across `realloc`, and replaced invalid Unicode scalars with `U+FFFD` in `sph_string_buf_push_char`.
- **DEF-035-18 (Allocator Thread-Exit Pin & Accounting `[CORE-02]`):** Pinned chunk directory lock (`SPH_HAZARD_DIR_LOCKED`) across pointer validation until explicit unpin, synchronized cross-thread memory/quarantine counters, cached Win32 CSPRNG handles, enforced `O_CLOEXEC`, escaped Chrome Trace JSON names, and fixed `/` / `C:/` root containment & Win32 reserved device filtering.
- **DEF-035-19 (Ed25519 Validation):** Eliminated signed right-shift UB in `sph_fe_tobytes` and rejected non-canonical field coordinates (`y >= p`) and `(x = 0, sign = 1)` in `sph_ge_frombytes_vartime`.
- **DEF-035-20 (Async TLS Event Loop & Wakeups `[ASYNC-01]`/`[ASYNC-02]`):** Moved event-loop/coroutine globals to `SPH_TLS`, fixed lost wakeups with locked state re-checks and condition variable signaling (`g_event_loop_cv`), fixed main-thread `sph_promise_await` pumping, and added `mmap` + `mprotect(PROT_NONE)` fiber guard pages on POSIX.
- **DEF-035-21 (HTTP & WebSocket Framing):** Enforced `EPOLL_CLOEXEC`, `FD_CLOEXEC`, `MSG_NOSIGNAL`/`SO_NOSIGPIPE`, rejected HTTP `Transfer-Encoding` smuggling, malformed HTTP status versions, embedded NULs, and header CRLF injection; migrated Win32 polling from `select` to `WSAPoll`; implemented WebSocket iterative ping loops, `Sec-WebSocket-Accept` verification, post-handshake `leftover` buffering, fragmented reassembly, UTF-8 checks, and `len < 0` guards.
- **DEF-035-22 (Compat Provenance & Implode/SQLite):** Added 16-shard handle provenance registry preventing MSB-tagged immediate / cross-type dereferences in `sph_array`, `sph_object`, `sph_pdo`, `sph_pdo_statement`, and `sph_curl_handle`; fixed `sph_php_implode` quadratic/overflow behavior and `sph_sqlite_ensure_loaded` atomic init + `sqlite3_free`.
- **DEF-035-23 (GUI Resource Safety):** Added overflow checks and clamped `int64_t` rect/blend/lightmap math (`gui_canvas.c`), atomic CS initialization and `waveOutReset` join ordering (`gui.c`, `gui_audio.c`), double-NUL dialog filters (`gui_win32.c`), X11 child cleanup (`gui_x11.c`), and `WebView2Loader.dll` `FreeLibrary` leak cleanup (`gui_webview.c`).

