# SantientPHP Version Alignment & Compiler Rebuild Plan

## Goal
Ensure all active (non-historical) files in the repository report the current release version (`0.3.5` / `SPH_VERSION_STRING`) instead of `0.2.2` or stale `0.3.x` strings, and ensure the compiler binary built and installed on this PC matches `HEAD`.

## Files to Modify
- [install.ps1](file:///c:/Users/waula/OneDrive/Desktop/santientphp/install.ps1#L547): update fallback `$SphVersion` from `"0.2.2"` to `"0.3.5"`.
- [tools/package_release.ps1](file:///c:/Users/waula/OneDrive/Desktop/santientphp/tools/package_release.ps1#L20): update fallback `$Version` from `"0.2.2"` to `"0.3.5"`.
- [tools/benchmarks/run_benchmarks.py](file:///c:/Users/waula/OneDrive/Desktop/santientphp/tools/benchmarks/run_benchmarks.py#L35): update fallback version from `"0.2.2"` to `"0.3.5"`.
- [playground/examples.js](file:///c:/Users/waula/OneDrive/Desktop/santientphp/playground/examples.js#L85): update `"SantientPHP 0.2.2 Flagship Showcase"` to `"SantientPHP 0.3.5 Flagship Showcase"`.
- [playground/index.html](file:///c:/Users/waula/OneDrive/Desktop/santientphp/playground/index.html#L24): update `"v0.3.0 Roadmap"` link label to `"Roadmap"`.
- [tools/demos/record_demos.py](file:///c:/Users/waula/OneDrive/Desktop/santientphp/tools/demos/record_demos.py#L134-L161): update `"v0.2.2"` strings to `"v0.3.5"`.
- [compiler/lint/LintEngine.cpp](file:///c:/Users/waula/OneDrive/Desktop/santientphp/compiler/lint/LintEngine.cpp#L638): include `"compiler/Version.hpp"` and replace hardcoded `"0.3.0"` SARIF driver version with `SPH_VERSION_STRING`.
- [README.md](file:///c:/Users/waula/OneDrive/Desktop/santientphp/README.md): update active `0.3.0` release artifact, doctor output, and current version references to `0.3.5`.
- [docs/tutorials/getting_started.md](file:///c:/Users/waula/OneDrive/Desktop/santientphp/docs/tutorials/getting_started.md#L194-L206): update `santientphp-0.3.2.vsix` and section heading to `0.3.5`.
- [docs/specification/sph_1.0_spec.md](file:///c:/Users/waula/OneDrive/Desktop/santientphp/docs/specification/sph_1.0_spec.md#L3-L18): update `v0.3.2` implementation baseline references to `v0.3.5`.

## Verification & Install
1. Rebuild `build` and `build_rel` and run `sph_tests.exe`.
2. Reinstall updated binaries/configs to `C:\Program Files\SantientPHP` (or verify whether elevation is required).
3. Verify `sphc --version`, `sph --version`, `santientphp --version`, `sphc doctor`, and `git grep` for `0.2.2`.

