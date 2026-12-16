#!/usr/bin/env python3
"""
Idempotent GitHub Roadmap & Good First Issue publisher for SantientPHP.
Requires GitHub CLI (`gh`) authenticated with repo scope (`gh auth login`).

Usage:
  python tools/github/seed_community_issues.py --dry-run
  python tools/github/seed_community_issues.py --apply
"""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
from typing import Any

REPO = "Moodlood/santientphp"
MILESTONE_TITLE = "v0.3.0"
MILESTONE_DESC = (
    "v0.3.0: Platform Parity (macOS Cocoa/Metal GUI), Native AArch64 CodeGen, "
    "Package Registry & SemVer Resolution, wasm32-wasi Target, and Tooling."
)

LABELS = [
    ("good first issue", "7057ff", "Good for newcomers"),
    ("roadmap", "0e8a16", "Tracked v0.3.0+ roadmap milestone item"),
    ("stdlib", "1d76db", "Standard library (.sph modules)"),
    ("examples", "bfdadc", "Example applications and demos"),
    ("vscode", "0075ca", "VS Code extension & LSP tooling"),
    ("compiler", "d93f0b", "Compiler frontend, IR, optimizer, or codegen"),
    ("playground", "5319e7", "WebAssembly playground & docs"),
]

ROADMAP_ISSUES: list[dict[str, Any]] = [
    {
        "title": "[Roadmap v0.3.0] macOS Native Cocoa / Metal GUI Backend (runtime/gui/gui_macos.m)",
        "labels": ["roadmap", "enhancement"],
        "milestone": MILESTONE_TITLE,
        "body": """## Goal
Implement a zero-dependency native macOS GUI backend matching the existing Windows Win32 (`runtime/gui/gui.c`) and Linux X11/GLX (`runtime/gui/gui_x11.c`) backends.

## Scope
- Implement `runtime/gui/gui_macos.m` using AppKit (`NSApplication`, `NSWindow`, `NSButton`, `NSTextField`, `NSProgressIndicator`) and CoreGraphics/Metal `Canvas2D` presentation.
- Wire `sph_gui_*` and `sph_canvas_*` symbols in `CMakeLists.txt` for `APPLE` targets (`-framework Cocoa -framework QuartzCore`).
- Add a macOS CI job in `.github/workflows/ci.yml`.

See [ROADMAP.md](https://github.com/Moodlood/santientphp/blob/main/ROADMAP.md).""",
    },
    {
        "title": "[Roadmap v0.3.0] Native AArch64 Direct Code Generator (AAPCS64)",
        "labels": ["roadmap", "compiler", "enhancement"],
        "milestone": MILESTONE_TITLE,
        "body": """## Goal
Add a native `AArch64CodeGen` backend (`compiler/codegen/aarch64/`) targeting Apple Silicon (`aarch64-apple-darwin`) and Linux ARM64 (`aarch64-unknown-linux-gnu`) directly from verified SPHIR.

## Scope
- Implement AAPCS64 calling convention (`x0`–`x7`, `d0`–`d7`), linear-scan register allocation bindings, and stack frame layout.
- Validate instruction selection parity against `X86_64CodeGen` via `sph_diff_fuzz` and backend parity tests.

See [ROADMAP.md](https://github.com/Moodlood/santientphp/blob/main/ROADMAP.md).""",
    },
    {
        "title": "[Roadmap v0.3.0] Package Registry Client & Transitive SemVer Resolution",
        "labels": ["roadmap", "enhancement"],
        "milestone": MILESTONE_TITLE,
        "body": """## Goal
Extend `sphc pkg` (`compiler/package/PackageManager.cpp`, `SemVer.hpp`, `Lockfile.hpp`) beyond path and git dependencies to support a central/decentralized package registry.

## Scope
- Add `sphc pkg search <query>` and `sphc pkg publish` subcommands.
- Resolve transitive SemVer ranges and record deterministic SHA-256 checksums in `sph.lock`.

See [ROADMAP.md](https://github.com/Moodlood/santientphp/blob/main/ROADMAP.md).""",
    },
    {
        "title": "[Roadmap v0.3.0] WebAssembly Compilation Target (--target wasm32-wasi)",
        "labels": ["roadmap", "compiler", "enhancement"],
        "milestone": MILESTONE_TITLE,
        "body": """## Goal
Allow `sphc build --target wasm32-wasi` to compile `.sph` user programs directly to standalone `.wasm` binaries for browser and WASI runtimes.

## Scope
- Register `wasm32-wasi` in `compiler/target/Target.cpp`.
- Emit WASI-compatible LLVM IR or native Wasm sections and pair with a lightweight `libsph_core` WASI runtime archive.

See [ROADMAP.md](https://github.com/Moodlood/santientphp/blob/main/ROADMAP.md).""",
    },
    {
        "title": "[Roadmap v0.3.0] Debug Adapter Protocol (sphc dap) for VS Code Breakpoints",
        "labels": ["roadmap", "vscode", "enhancement"],
        "milestone": MILESTONE_TITLE,
        "body": """## Goal
Expose a Debug Adapter Protocol (`sphc dap`) bridge over GDB/LLDB using the DWARF line tables and GNU CFI metadata already emitted by `X86_64CodeGen`.

## Scope
- Add `sphc dap` subcommand in `tools/sphc/main.cpp`.
- Register debugger launch configurations in `editors/vscode/package.json`.

See [ROADMAP.md](https://github.com/Moodlood/santientphp/blob/main/ROADMAP.md).""",
    },
]

GOOD_FIRST_ISSUES: list[dict[str, Any]] = [
    {
        "title": "[Good First Issue] Add i64/f32/f64 math helpers (clamp, sign, lerp, pow_i64) to std/core.sph",
        "labels": ["good first issue", "stdlib"],
        "body": """## Summary
`stdlib/std/core.sph` (and `stdlib/core.sph`) currently provide `min_i32`, `max_i32`, `clamp_i32`, `abs_i32`, `min_f64`, `max_f64`, and `abs_f64`. Adding matching helpers for `i64` and `f32` plus `sign_i32`, `lerp_f64`, and `pow_i64` will make numerical `.sph` code much cleaner.

## Files to Modify
- `stdlib/std/core.sph` & `stdlib/core.sph`
- `tests/stdlib/test_stdlib.cpp` (add unit tests verifying edge cases like `pow_i64(2, 0)` and negative `clamp_i64`)

## Acceptance Criteria
- All new helpers compile cleanly under `-O0` and `-O3`.
- `./build/bin/sph_tests` passes 100%.""",
    },
    {
        "title": "[Good First Issue] Add VS Code code snippets for fn, async fn, struct, #[repr(C)], match, and #[test]",
        "labels": ["good first issue", "vscode"],
        "body": """## Summary
The VS Code extension (`editors/vscode/`) already provides TextMate syntax highlighting and `sphc lsp` integration, and lists `"Snippets"` in `editors/vscode/package.json`, but doesn't ship a `snippets/santientphp.json` file yet.

## Files to Create / Modify
- Create `editors/vscode/snippets/santientphp.json` with snippets for `fn`, `async fn`, `struct`, `#[repr(C)] struct`, `enum`, `match`, `defer`, and `#[test]`.
- Register `"contributes.snippets"` in `editors/vscode/package.json`.

## Acceptance Criteria
- Snippets appear in VS Code autocomplete for `.sph` files and `npm run compile` in `editors/vscode` succeeds.""",
    },
    {
        "title": "[Good First Issue] Add a mini HTTP JSON API server example (examples/http_mini_server.sph)",
        "labels": ["good first issue", "examples"],
        "body": """## Summary
Create a concise, self-contained example demonstrating SantientPHP's zero-dependency `std/web.sph` HTTP server + `std/json.sph` response formatting (e.g., `/health` and `/api/echo` endpoints).

## Files to Create
- `examples/http_mini_server.sph`

## Acceptance Criteria
- Compiles cleanly with `sphc build examples/http_mini_server.sph -O2` (passing `-lws2_32` on Windows if needed).
- Includes clear comments showing how to test with `curl http://127.0.0.1:8080/health`.""",
    },
    {
        "title": "[Good First Issue] Add a 128-bit SIMD particle simulation GUI example (examples/gui_simd_particles.sph)",
        "labels": ["good first issue", "examples"],
        "body": """## Summary
Combine `std/gui.sph` (`Canvas2D`) with `f32x4` 128-bit SIMD vectors to render an animated particle bounce demo in a zero-dependency native Win32/X11 window.

## Files to Create
- `examples/gui_simd_particles.sph` (use `examples/gui_canvas_simd.sph` and `examples/simd_vectors.sph` as references).

## Acceptance Criteria
- Compiles cleanly with `sphc build --gui examples/gui_simd_particles.sph -O3`.
- Updates particle positions using `f32x4` operations and draws via `canvas_clear` / `canvas_fill_rect` / `canvas_present`.""",
    },
    {
        "title": "[Good First Issue] Add ASCII string helpers (str_starts_with, str_ends_with, str_trim) to stdlib",
        "labels": ["good first issue", "stdlib"],
        "body": """## Summary
Add common string prefix/suffix and whitespace trimming utilities to `stdlib/std/fmt.sph` (or a dedicated `stdlib/std/str.sph` module) with comprehensive unit tests.

## Acceptance Criteria
- Implement `str_starts_with(s: string, prefix: string): bool`, `str_ends_with(s: string, suffix: string): bool`, and `str_trim_ascii(s: string): string`.
- Add test coverage in `tests/stdlib/test_stdlib.cpp` and verify `./build/bin/sph_tests` passes.""",
    },
    {
        "title": "[Good First Issue] Add 'did you mean ...?' Levenshtein suggestions for undefined symbols in SemanticAnalyzer",
        "labels": ["good first issue", "compiler"],
        "body": """## Summary
When a user misspells a variable or function name, `SemanticAnalyzer` (`compiler/semantic/SemanticAnalyzer.cpp`) currently reports an undefined symbol diagnostic. Adding a small Levenshtein distance helper to suggest the closest in-scope symbol (`did you mean 'result'?`) will dramatically improve developer ergonomics.

## Files to Modify
- `compiler/semantic/SemanticAnalyzer.cpp`
- `tests/semantic/test_negative_suite.cpp` (verify suggestion text appears on typo)

## Acceptance Criteria
- Suggestions trigger when edit distance <= 2 and scope lookup fails.
- `./build/bin/sph_tests` passes 100%.""",
    },
    {
        "title": "[Good First Issue] Add `--diff` flag to `sphc fmt` for CI formatting checks",
        "labels": ["good first issue", "compiler"],
        "body": """## Summary
`sphc fmt` currently supports `--check` and `--stdout` in `tools/sphc/main.cpp` and `compiler/formatter/Formatter.cpp`. Adding a `--diff` flag that prints line-by-line differences when a file is unformatted makes CI failures immediately actionable.

## Files to Modify
- `tools/sphc/main.cpp`
- `tests/formatter/test_formatter.cpp`

## Acceptance Criteria
- `sphc fmt --diff <file.sph>` exits with code `1` and prints changed lines when formatting differs, or exits `0` with no output when already formatted.""",
    },
    {
        "title": "[Good First Issue] Add interactive Borrow Checker & Result<T, E> lessons to the Web Playground",
        "labels": ["good first issue", "playground"],
        "body": """## Summary
Add two curated presets to `playground/examples.js`:
1. **Result<T, E> & `?` Error Propagation** (demonstrating safe error handling without exceptions).
2. **Ownership & Borrow Checker** (showing a move/borrow diagnostic and its fix).

## Files to Modify
- `playground/examples.js`

## Acceptance Criteria
- Presets run cleanly in the browser playground (`node --check playground/examples.js` passes) and produce expected stdout/diagnostics.""",
    },
]


def run_gh(args: list[str], capture: bool = True) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["gh", *args],
        text=True,
        capture_output=capture,
        encoding="utf-8",
    )


def ensure_auth() -> None:
    proc = run_gh(["auth", "status"])
    if proc.returncode != 0:
        print("ERROR: GitHub CLI (`gh`) is not authenticated.", file=sys.stderr)
        print("Run `gh auth login` first, then re-run this script with --apply.", file=sys.stderr)
        sys.exit(1)


def ensure_labels(dry_run: bool) -> None:
    proc = run_gh(["label", "list", "--repo", REPO, "--limit", "100", "--json", "name"])
    existing = set()
    if proc.returncode == 0 and proc.stdout.strip():
        existing = {item["name"].lower() for item in json.loads(proc.stdout)}

    for name, color, desc in LABELS:
        if name.lower() in existing:
            print(f"[label] exists: {name}")
            continue
        if dry_run:
            print(f"[dry-run] would create label: {name} (#{color})")
        else:
            res = run_gh(["label", "create", name, "--repo", REPO, "--color", color, "--description", desc, "--force"])
            if res.returncode != 0:
                print(f"[label] warning creating {name}: {res.stderr.strip()}")
            else:
                print(f"[label] created: {name}")


def ensure_milestone(dry_run: bool) -> None:
    proc = run_gh(["api", f"repos/{REPO}/milestones?state=all"])
    existing = set()
    if proc.returncode == 0 and proc.stdout.strip():
        existing = {m["title"] for m in json.loads(proc.stdout)}

    if MILESTONE_TITLE in existing:
        print(f"[milestone] exists: {MILESTONE_TITLE}")
        return
    if dry_run:
        print(f"[dry-run] would create milestone: {MILESTONE_TITLE}")
        return
    res = run_gh([
        "api", f"repos/{REPO}/milestones",
        "-X", "POST",
        "-f", f"title={MILESTONE_TITLE}",
        "-f", f"description={MILESTONE_DESC}",
    ])
    if res.returncode != 0:
        print(f"[milestone] warning: {res.stderr.strip()}")
    else:
        print(f"[milestone] created: {MILESTONE_TITLE}")


def fetch_existing_issue_titles() -> set[str]:
    proc = run_gh(["issue", "list", "--repo", REPO, "--state", "all", "--limit", "200", "--json", "title"])
    if proc.returncode != 0 or not proc.stdout.strip():
        return set()
    return {item["title"] for item in json.loads(proc.stdout)}


def publish_issues(issues: list[dict[str, Any]], existing_titles: set[str], dry_run: bool) -> None:
    for item in issues:
        title = item["title"]
        if title in existing_titles:
            print(f"[issue] already exists: {title}")
            continue
        if dry_run:
            print(f"[dry-run] would create issue: {title} (labels={item['labels']})")
            continue
        cmd = [
            "issue", "create",
            "--repo", REPO,
            "--title", title,
            "--body", item["body"],
        ]
        for lbl in item["labels"]:
            cmd.extend(["--label", lbl])
        if item.get("milestone"):
            cmd.extend(["--milestone", item["milestone"]])
        res = run_gh(cmd)
        if res.returncode != 0:
            print(f"[issue] FAILED {title}: {res.stderr.strip()}", file=sys.stderr)
        else:
            print(f"[issue] created: {res.stdout.strip()}")


def main() -> int:
    parser = argparse.ArgumentParser(description="Seed SantientPHP v0.3.0 roadmap and good first issues.")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--dry-run", action="store_true", help="Preview actions without creating GitHub objects (default).")
    mode.add_argument("--apply", action="store_true", help="Create labels, milestone, and issues on GitHub.")
    args = parser.parse_args()
    dry_run = not args.apply

    if not dry_run:
        ensure_auth()

    existing_titles: set[str] = set()
    if not dry_run or run_gh(["auth", "status"]).returncode == 0:
        ensure_labels(dry_run)
        ensure_milestone(dry_run)
        existing_titles = fetch_existing_issue_titles()
    else:
        print("[dry-run] gh not authenticated; previewing all planned creations offline.")

    publish_issues(ROADMAP_ISSUES, existing_titles, dry_run)
    publish_issues(GOOD_FIRST_ISSUES, existing_titles, dry_run)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

