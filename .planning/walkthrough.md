# SantientPHP Version Alignment & Compiler Rebuild Walkthrough

## Summary of Changes

Updated all non-historical `0.2.2` and stale `0.3.x` version references to `0.3.5` (or `SPH_VERSION_STRING`), rebuilt both Debug (`build`) and Release (`build_rel`) compiler toolchains from `HEAD` + local edits, and verified the full test suite and sandbox installer.

### Changed Files
- [compiler/lint/LintEngine.cpp](file:///c:/Users/waula/OneDrive/Desktop/santientphp/compiler/lint/LintEngine.cpp#L638): included `compiler/Version.hpp` and replaced hardcoded `"0.3.0"` SARIF driver version with `SPH_VERSION_STRING`.
- [install.ps1](file:///c:/Users/waula/OneDrive/Desktop/santientphp/install.ps1#L547): updated fallback `$SphVersion` from `"0.2.2"` to `"0.3.5"`.
- [tools/package_release.ps1](file:///c:/Users/waula/OneDrive/Desktop/santientphp/tools/package_release.ps1#L20): updated fallback `$Version` from `"0.2.2"` to `"0.3.5"`.
- [tools/benchmarks/run_benchmarks.py](file:///c:/Users/waula/OneDrive/Desktop/santientphp/tools/benchmarks/run_benchmarks.py#L35): updated fallback version from `"0.2.2"` to `"0.3.5"`.
- [playground/examples.js](file:///c:/Users/waula/OneDrive/Desktop/santientphp/playground/examples.js#L85): updated `"SantientPHP 0.2.2 Flagship Showcase"` to `"SantientPHP 0.3.5 Flagship Showcase"`.
- [playground/index.html](file:///c:/Users/waula/OneDrive/Desktop/santientphp/playground/index.html#L24): updated `"v0.3.0 Roadmap"` link label to `"Roadmap"`.
- [tools/demos/record_demos.py](file:///c:/Users/waula/OneDrive/Desktop/santientphp/tools/demos/record_demos.py#L134-L161): updated `"v0.2.2"` demo banner and terminal window titles to `"v0.3.5"`.
- [README.md](file:///c:/Users/waula/OneDrive/Desktop/santientphp/README.md): updated active `0.3.0` release artifact names, `Doctor [v0.3.0]` sample output, VSIX install filenames, and current version links to `0.3.5` (leaving historical `v0.2.2`/`v0.2.1`/`v0.3.4` release archive links intact).
- [docs/tutorials/getting_started.md](file:///c:/Users/waula/OneDrive/Desktop/santientphp/docs/tutorials/getting_started.md#L194-L206): updated `santientphp-0.3.2.vsix` and section 9 heading to `0.3.5`.
- [docs/specification/sph_1.0_spec.md](file:///c:/Users/waula/OneDrive/Desktop/santientphp/docs/specification/sph_1.0_spec.md#L3-L18): updated `v0.3.2` implementation baseline references to `v0.3.5`.

## Verification Commands & Observed Outcomes

- `ninja -C build` -> exited 0; rebuilt `libsphc_core.a`, `sph_fuzz_lp.exe`, `sph_diff_fuzz.exe`, `sphc.exe` (SHA-256 `4501395D14DDFAB3CB01FBC40C043FA2D976175A687FD9C457BCA8ECDA678C54`), and `sph_tests.exe`.
- `ninja -C build_rel` -> exited 0; rebuilt Release targets.
- `.\build_rel\bin\sph_tests.exe` -> exited 0; `Test Summary: 6821 passed, 0 failed.`
- `.\build\bin\sphc.exe --version` -> exited 0; printed `sphc 0.3.5` / `Baseline: SPH 0.3.5`.
- `.\build\bin\sphc.exe lint --format=sarif examples\hello.sph` -> exited 0; emitted `"driver":{"name":"sphc lint","version":"0.3.5"}`.
- `.\tools\verify_install.ps1` -> exited 0; `[OK] Clean install, v0.3.4 -> v0.3.5 upgrade, and uninstall verified cleanly.`
- `git grep -n "0\.2\.2" -- ':!docs/releases/v0.2.2/*' ':!.planning/*'` -> only historical links at [README.md](file:///c:/Users/waula/OneDrive/Desktop/santientphp/README.md#L100) and [README.md](file:///c:/Users/waula/OneDrive/Desktop/santientphp/README.md#L528) remain.

## Open Issues / Remaining Step

- **System-wide install update (`C:\Program Files\SantientPHP`):** Direct write access to `C:\Program Files\SantientPHP` is denied in this non-elevated session (`Access to the path 'C:\Program Files\SantientPHP\.write_test' is denied`), so `C:\Program Files\SantientPHP\bin\sphc.exe` still holds the earlier `0.3.5` build (SHA-256 `CF56233F58DF142A2CA5B0E94EEB07C9AC9C5E13397C81BA58B810F7EED0FD20`). To update it with the freshly built binaries (`4501395D...`), run in an elevated PowerShell prompt:
  ```powershell
  powershell -ExecutionPolicy Bypass -File .\install.ps1 -SkipBuild -SkipResourceCheck
  ```
