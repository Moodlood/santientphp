# SantientPHP v0.3.5 Release Readiness Summary

**Release Tag Policy (`AGENTS.md`):** Patch release `0.3.5` does **not** create or push a Git tag (`v0.3.5`). Changes land directly on `main` and are gated by CI workflows (`.github/workflows/ci.yml`).

---

## 1. Readiness Checklist

- [x] Pre-v0.4 audit defects across Compiler/Optimizer/Codegen, Frontend/BorrowChecker, Core/Async Runtime, Net/Compat/GUI, and Tooling/Packaging resolved and regression-tested.
- [x] Policy decisions #1 (`0.3.5` version bump without tag), #2 (`sph_curl_exec` `false`/`http_code = 0` transport failure + POSIX socket HTTP + `allow_url_fopen = Off`), and #3 (`gui_webview.c` `NULL` stub without `WebView2Loader.dll` leak) implemented and verified.
- [x] Release (`-O3`), Debug (`-O0`), and UBSan-trap (`-fsanitize=undefined -fsanitize-undefined-trap-on-error -fno-sanitize=vptr`) builds pass `6,821 / 6,821` unit/regression tests and `5,000` fuzzer iterations cleanly.
- [x] `sphc test tests/sph` passes at `-O0` and `-O3 --verify-each-pass` (zero IR verification errors).
- [x] PE security hardening (`HIGH_ENTROPY_VA`, `DYNAMIC_BASE`, `NX_COMPAT`), version consistency (`0.3.5`), zero-emoji formatting, and VS Code extension build (`355.5kb`) verified.
- [x] Documentation (`CHANGELOG.md`, `README.md`, `ROADMAP.md`, `docs/platform_matrix.md`, `docs/standard_library/modules.md`, `docs/releases/v0.3.5/*`) updated.

---

## 2. Known Limitations Carried Intentionally Out of v0.3

1. **Embedded WebView (`sph_webview_create`)**: Remains an intentionally unsupported stub returning `NULL` cleanly in `v0.3.x`. Full multi-platform browser-engine embedding is deferred beyond v0.3.
2. **POSIX HTTPS Client**: POSIX builds execute plaintext `http://` requests through `libsph_net` sockets and fail closed (`false` / `http_code = 0`) for `https://` URLs without downgrading to HTTP. Native POSIX TLS client support is deferred beyond v0.3.
3. **CI Cross-OS Sanitizers & macOS Verification**: Local verification ran on Windows x86_64 (`Release`, `Debug`, and trapping UBSan). Full Linux ASan/LSan/TSan, LLVM `llc`/`clang` backend execution, and macOS `aarch64` checks run in GitHub Actions CI.

