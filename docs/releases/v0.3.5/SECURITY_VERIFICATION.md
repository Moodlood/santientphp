# SantientPHP v0.3.5 Security & Verification Report

**Version:** `0.3.5` (no Git tag created per `AGENTS.md`)
**Host Verified Locally:** Windows x86_64 (`x86_64-w64-windows-gnu`, MinGW-w64 GCC `15.2.0`, GNU Binutils `2.45.1`, GDB `17.1`, Node/TypeScript)

---

## 1. Test, Fuzzer & Build Matrix

| Verification Check | Configuration / Scope | Observed Result |
|---|---|---|
| **C++ / Runtime Unit & Regression Suite (`sph_tests.exe`)** | Release (`-O3`, MinGW-w64 GCC `15.2.0`) | **6,821 passed, 0 failed** |
| **C++ / Runtime Unit & Regression Suite (`sph_tests.exe`)** | Debug (`-O0`, MinGW-w64 GCC `15.2.0`) | **6,821 passed, 0 failed** |
| **UBSan Trap Build (`sph_tests.exe`)** | `RelWithDebInfo` with `-fsanitize=undefined -fsanitize-undefined-trap-on-error -fno-sanitize=vptr` | **6,821 passed, 0 failed** |
| **Differential Compiler Fuzzer (`sph_diff_fuzz.exe`)** | Release (`200` IR/VerifyEachPass/CodeGen iterations + `10` native `-O0` vs `-O3` checks) | **Passed (0 mismatches)** |
| **Synthetic Parser / Protocol Fuzzer (`sph_fuzz_lp.exe`)** | Release + Debug + UBSan-trap (`5,000` synthetic iterations) | **Passed (0 crashes)** |
| **SantientPHP Self-Hosted Suite (`sphc test tests/sph`)** | Release host (`-O0` and `-O3 --verify-each-pass` across all 5 `.sph` suites) | **All active tests passed (`19` passed, `0` failed, `1` `#[ignore]`)** |
| **Binary Hardening (`sphc build -O2 --no-cache` + `objdump -p`)** | PE x86_64 output (`examples/hello.sph`) | **`HIGH_ENTROPY_VA`, `DYNAMIC_BASE`, `NX_COMPAT` verified** |
| **CLI & Config (`sphc`)** | `--version`, `doctor`, `--bogus-flag`, `profile --profile-mem` | **Exit 0 (`0.3.5`, `sph.ini` OK, `Live Bytes at Exit: 0`), exit 1 on unknown flag** |
| **VS Code Extension (`editors/vscode`)** | `npm --prefix editors/vscode run compile` (`tsc --noEmit` + `esbuild`) | **Passed (`out/extension.js` `355.5kb`)** |

---

## 2. Specific Hardening Controls Verified in `tests/runtime/test_hardening_v035.cpp`

1. **HTTP / cURL Failure & Error Status Parity:** `sph_curl_exec` returns `false` (`sph_value_to_bool == 0`) with `http_code == 0` on unsupported schemes and unreachable ports, while distinguishing HTTP `200`, `404`, and `500` responses against a local loopback server without leaks.
2. **WebView Stub Cleanup:** Repeated `sph_webview_create` calls return `NULL` cleanly without retaining extra `WebView2Loader.dll` module references (`GetModuleHandleExW` / module refcount invariant checked).
3. **Compiler / Optimizer / Backend Parity:** Unsigned `u64` division, modulo, comparisons, float-to-bool (`-0.0`), `i32`/`u8` constant folding, `BorrowChecker` `E0597` dangling-pointer rejection, and parser literal overflow `E0200` diagnostics verified across `-O0`, `-O3`, and LLVM IR emission.
4. **Runtime & Network Invariants:** `sph_string_append_len` self-concatenation aliasing across `realloc`, `U+FFFD` UTF-8 fallback, Win32 root containment + reserved DOS device rejection, default-off `allow_url_fopen` (`sph_file_read("http://...")` blocked), WebSocket `Sec-WebSocket-Accept` rejection on forged keys, fragmented WebSocket reassembly, `compat` handle provenance checks rejecting MSB-tagged immediates, `gui_canvas` overflow & non-finite lighting rejection, `IniConfig` strict boolean/`runtime_source` validation, and cross-thread async `sph_promise_await` wakeup without lost notifications.

---

## 3. Environment Coverage Boundaries (Honest Scope Note)

- **Locally Executed:** Windows x86_64 (`Release`, `Debug`, `RelWithDebInfo` with trapping UBSan), runtime slab/arena leak profiler (`--profile-mem`, `sph_current_bytes() == 0`), Win32 `WebView2Loader.dll` handle check, PE security characteristics (`objdump -p`), and VS Code TypeScript/esbuild build.
- **Not Executed Locally (Verified via GitHub Actions CI upon push to `main`):**
  - **Linux (`ubuntu-latest`) GCC/Clang + ASan/LSan/TSan & POSIX Socket Client (`http://` + HTTPS non-downgrade):** Local Windows host has no WSL Linux distribution installed (`wsl -l` exited `1`) and MinGW-w64 GCC `15.2.0` lacks `libasan`/`libubsan` runtime archives and `clang`/`llc`.
  - **macOS (`macos-latest`, `aarch64` / LLVM backend):** Local host is Windows x86_64.
