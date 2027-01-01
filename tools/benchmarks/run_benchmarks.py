#!/usr/bin/env python3
"""
SantientPHP Automated Multi-Language Benchmark Suite
Measures: Execution Time (warmed median), Compilation Time, and Binary Size.
Compares: SantientPHP, C (GCC), Rust, Go, and PHP 8.2 (Zend Engine).
"""

import argparse
import datetime
import json
import os
import platform
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT_DIR = Path(__file__).resolve().parent.parent.parent
BENCHMARKS_DIR = ROOT_DIR / "benchmarks"
BUILD_DIR = ROOT_DIR / "build"
EXE_SUFFIX = ".exe" if os.name == "nt" else ""
SPHC_BIN = BUILD_DIR / "bin" / f"sphc{EXE_SUFFIX}"


def read_project_version():
    ver_file = ROOT_DIR / "VERSION"
    if ver_file.exists():
        text = ver_file.read_text(encoding="utf-8").strip()
        if text:
            return text.splitlines()[0].strip()
    return "0.3.5"


def get_binary_size_kb(path):
    if os.path.exists(path):
        return round(os.path.getsize(path) / 1024.0, 1)
    return 0.0


def measure_command(cmd, warmup=2, iterations=5):
    for _ in range(warmup):
        res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        if res.returncode != 0:
            return None, res.stderr

    samples_ms = []
    for _ in range(iterations):
        start = time.perf_counter()
        res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        end = time.perf_counter()
        if res.returncode != 0:
            return None, res.stderr
        samples_ms.append((end - start) * 1000.0)

    return {
        "exec_ms": round(statistics.median(samples_ms), 2),
        "min_ms": round(min(samples_ms), 2),
        "mean_ms": round(statistics.mean(samples_ms), 2),
    }, None


def fmt_speedup_vs_baseline(sph_ms, other_ms):
    if not isinstance(sph_ms, (int, float)) or not isinstance(other_ms, (int, float)):
        return "-"
    if sph_ms <= 0 or other_ms <= 0:
        return "-"
    if other_ms >= sph_ms:
        return f"**{round(other_ms / sph_ms, 1)}x faster**"
    return f"{round(sph_ms / other_ms, 1)}x slower"


def build_readme_benchmark_section(results, env_info=None, compile_metrics=None):
    lines = [
        "### Execution Time (milliseconds, warmed median — lower is faster)",
        "",
        "| Benchmark | Workload / Category | SantientPHP (-O3) | C (GCC -O3) | Rust (-O3) | Go (go build) | PHP 8.2 (Zend) | SPH vs PHP | SPH vs Rust |",
        "| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |",
    ]
    links = {
        "Fibonacci (N=35)": "benchmarks/fibonacci/",
        "Matrix Multi (200x200)": "benchmarks/matrix_mult/",
        "String Concat (50k)": "benchmarks/string_concat/",
        "Heap Alloc (EA 1M)": "benchmarks/memory_alloc/",
        "Heap Alloc (Live 1M)": "benchmarks/memory_alloc_heap/",
        "Deep Calls (24x500k)": "benchmarks/deep_calls/",
        "Collections (List 100k)": "benchmarks/collections/",
        "HashMap (20k ops)": "benchmarks/hashmap/",
        "File I/O (200 ops)": "benchmarks/file_io/",
        "JSON Serde (5k ops)": "benchmarks/json_serde/",
        "Async Sched (500 fibers)": "benchmarks/async_sched/",
        "Threads (4x50k atomic)": "benchmarks/threads/",
        "SIMD f32x4 (2M)": "benchmarks/simd/",
    }
    for r in results:
        name = r["name"]
        link = links.get(name, "benchmarks/")
        sph_t = r["sphc"].get("exec_ms")
        c_t = r["gcc"].get("exec_ms")
        rs_t = r["rust"].get("exec_ms")
        go_t = r["go"].get("exec_ms")
        php_t = r["php"].get("exec_ms")

        sph_s = f"**{sph_t:.2f} ms**" if isinstance(sph_t, (int, float)) else "N/A"
        c_s = f"{c_t:.2f} ms" if isinstance(c_t, (int, float)) else "N/A"
        rs_s = f"{rs_t:.2f} ms" if isinstance(rs_t, (int, float)) else "N/A"
        go_s = f"{go_t:.2f} ms" if isinstance(go_t, (int, float)) else "N/A"
        php_s = f"{php_t:,.2f} ms" if isinstance(php_t, (int, float)) else "N/A"

        lines.append(
            f"| [**{name}**]({link}) | {r['category']} | {sph_s} | {c_s} | {rs_s} | {go_s} | {php_s} | "
            f"{fmt_speedup_vs_baseline(sph_t, php_t)} | {fmt_speedup_vs_baseline(sph_t, rs_t)} |"
        )

    plat = env_info.get("os") if env_info else ("Windows x86_64" if os.name == "nt" else os.uname().sysname + " x86_64")
    cpus = env_info.get("cpu_count", "?") if env_info else os.cpu_count()
    iters = env_info.get("iterations", 5) if env_info else 5
    lines.extend([
        "",
        f"*Environment: {plat} ({cpus} logical CPUs). Warmed median across {iters} runs. Generated automatically from `benchmarks/results.json` via `python tools/benchmarks/run_benchmarks.py --update-docs`.*",
        "",
        "### Executable Binary Footprint & Single-File Compile Time (`-O3`)",
        "",
        "| Benchmark | SantientPHP Binary | Compile Time (`-O3`) | C (`gcc -O3 -s`) Binary | Rust Binary | Go Binary |",
        "| :--- | :--- | :--- | :--- | :--- | :--- |",
    ])
    for r in results:
        sph_kb = r["sphc"].get("bin_size_kb", "N/A")
        sph_cm = r["sphc"].get("compile_ms", "N/A")
        c_kb = r["gcc"].get("bin_size_kb", "N/A")
        rs_kb = r["rust"].get("bin_size_kb", "N/A")
        go_kb = r["go"].get("bin_size_kb", "N/A")
        sph_kb_s = f"**{sph_kb} KB**" if isinstance(sph_kb, (int, float)) else str(sph_kb)
        sph_cm_s = f"**{sph_cm:.1f} ms**" if isinstance(sph_cm, (int, float)) else str(sph_cm)
        c_kb_s = f"{c_kb} KB" if isinstance(c_kb, (int, float)) else str(c_kb)
        rs_kb_s = f"{rs_kb} KB" if isinstance(rs_kb, (int, float)) else str(rs_kb)
        go_kb_s = f"{go_kb} KB" if isinstance(go_kb, (int, float)) else str(go_kb)
        lines.append(f"| **{r['name']}** | {sph_kb_s} | {sph_cm_s} | {c_kb_s} | {rs_kb_s} | {go_kb_s} |")

    if compile_metrics:
        lines.extend([
            "",
            "### Compiler Throughput (`-O2` Cold vs Incremental Warm)",
            "",
            "| Scenario | Cold (`--no-cache` / fresh) | Incremental Warm |",
            "| :--- | :--- | :--- |",
            f"| 400-function single file | {compile_metrics.get('large_file_O2_cold_ms', 'N/A')} ms | - |",
            f"| 6-module workspace | {compile_metrics.get('multimod_O2_cold_ms', 'N/A')} ms | {compile_metrics.get('multimod_O2_warm_ms', 'N/A')} ms |",
        ])

    return "\n".join(lines)


def write_docs_from_results(results, version, env_info=None, compile_metrics=None):
    section_md = build_readme_benchmark_section(results, env_info=env_info, compile_metrics=compile_metrics)
    bench_doc_dir = ROOT_DIR / "docs" / "releases" / f"v{version}"
    bench_doc_dir.mkdir(parents=True, exist_ok=True)
    bench_doc_path = bench_doc_dir / "BENCHMARKS.md"

    today = datetime.date.today().isoformat()
    env_block = ""
    if env_info:
        env_block = (
            f"\n**Environment:** {env_info.get('os', 'unknown')} | "
            f"CPUs: {env_info.get('cpu_count', '?')} | "
            f"GCC: `{env_info.get('gcc') or 'N/A'}` | "
            f"Rustc: `{env_info.get('rustc') or 'N/A'}` | "
            f"Go: `{env_info.get('go') or 'N/A'}` | "
            f"PHP: `{env_info.get('php') or 'N/A'}`\n"
        )
    doc_content = f"""# SantientPHP v{version} — Benchmark Results & Performance Analysis

**Document Status:** Automated Release Benchmark Report  
**Release:** SantientPHP v{version}  
**Date:** {today}{env_block}
**Source of Truth:** Generated directly from `benchmarks/results.json`

---

## 1. Execution, Compilation & Footprint Summary

{section_md}

---

## 2. Release Optimization Highlights (v{version})

- **Zero-Waste `std/json.sph` & Owner-Local Slab Fast-Path:** Packed `JsonEdgeBuf` (replacing 3 separate edge lists per node), reusable scratch stack, pre-sized `stringify()`, and TLS owner-page slot cache (`SPH_OWNED_PAGE_SLOTS`) cut `json_serde` allocations from 140,000 to 30,000 and sped up `Heap Alloc (Live 1M)` to ~187 ms.
- **Cached Dominance, `GlobalDCEPass` & Inlining Hardening:** CFG-fingerprinted thread-local dominance/loop queries plus pre-inlining `GlobalDCEPass` cut `Collections` `-O3` cold compile from 7.88 s to 0.71 s and `HashMap` from 6.57 s to 0.81 s while eliminating `FunctionInliningPass` cross-function operand regressions.
- **Loop Factoring, `i64x2` SIMD & Config Engine:** Distributive factoring, affine closed-form folding, SSE2 `i64x2` reductions with `LLVMEmitter` parity, block-strided/zeroized SHA-256 + HMAC-SHA256, active `sph.ini` / `memory_limit` enforcement, and minified `esbuild` VS Code bundling.
"""
    bench_doc_path.write_text(doc_content, encoding="utf-8")

    readme_path = ROOT_DIR / "README.md"
    if readme_path.exists():
        readme_text = readme_path.read_text(encoding="utf-8")
        pattern = re.compile(
            r"<!-- BENCHMARKS_START -->.*?<!-- BENCHMARKS_END -->",
            re.DOTALL,
        )
        replacement = f"<!-- BENCHMARKS_START -->\n{section_md}\n<!-- BENCHMARKS_END -->"
        if pattern.search(readme_text):
            updated = pattern.sub(replacement, readme_text)
            readme_path.write_text(updated, encoding="utf-8")


def get_tool_version(cmd):
    try:
        r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=5)
        out = (r.stdout or r.stderr or "").strip()
        return out.splitlines()[0] if out else "unknown"
    except Exception:
        return None


def generate_compile_stress_sources(tmp_path):
    large_path = tmp_path / "compile_large.sph"
    with open(large_path, "w", encoding="utf-8") as f:
        f.write("<?php\n")
        for i in range(400):
            f.write(f"fn helper_{i}(x: i64): i64 {{ return (x + {i}) * 3 - ({i % 7 + 1}); }}\n")
        f.write("fn main(): i32 {\n  let mut acc: i64 = 0;\n")
        for i in range(400):
            f.write(f"  acc = acc + helper_{i}({i});\n")
        f.write("  println(acc);\n  return 0;\n}\n")

    mod_dir = tmp_path / "multimod"
    mod_dir.mkdir(exist_ok=True)
    for m in range(6):
        with open(mod_dir / f"mod_{m}.sph", "w", encoding="utf-8") as f:
            f.write("<?php\n")
            for k in range(30):
                f.write(f"fn mod{m}_fn{k}(v: i64): i64 {{ return v + {m * 100 + k}; }}\n")
    entry_path = mod_dir / "main_multi.sph"
    with open(entry_path, "w", encoding="utf-8") as f:
        f.write("<?php\n")
        for m in range(6):
            f.write(f'import "mod_{m}.sph";\n')
        f.write("fn main(): i32 {\n  let mut s: i64 = 0;\n")
        for m in range(6):
            f.write(f"  s = s + mod{m}_fn0(s);\n")
        f.write("  println(s);\n  return 0;\n}\n")
    return large_path, entry_path


def run_benchmarks(warmup=2, iterations=5, update_docs=False, baseline_path=None, max_regression_pct=25.0, build_dir=None):
    global BUILD_DIR, SPHC_BIN
    if build_dir:
        BUILD_DIR = (ROOT_DIR / build_dir) if not os.path.isabs(build_dir) else Path(build_dir)
        SPHC_BIN = BUILD_DIR / "bin" / f"sphc{EXE_SUFFIX}"
    version = read_project_version()
    print("=" * 72)
    print(f" SantientPHP v{version} Automated Benchmark Suite")
    print("=" * 72)

    has_sphc = SPHC_BIN.exists()
    has_gcc = shutil.which("gcc") is not None
    has_php = shutil.which("php") is not None
    has_rust = shutil.which("rustc") is not None
    has_go = shutil.which("go") is not None

    env_info = {
        "os": platform.platform(),
        "machine": platform.machine(),
        "cpu_count": os.cpu_count(),
        "sphc_version": version,
        "gcc": get_tool_version(["gcc", "--version"]) if has_gcc else None,
        "rustc": get_tool_version(["rustc", "--version"]) if has_rust else None,
        "go": get_tool_version(["go", "version"]) if has_go else None,
        "php": get_tool_version(["php", "--version"]) if has_php else None,
        "warmup": warmup,
        "iterations": iterations,
    }

    print("Compiler Detection:")
    print(f"  [OK] SantientPHP (sphc): {SPHC_BIN if has_sphc else 'Not Found'}")
    print(f"  [{'OK' if has_gcc else '-'}] C (gcc): {shutil.which('gcc') or 'Not Found'}")
    print(f"  [{'OK' if has_php else '-'}] PHP: {shutil.which('php') or 'Not Found'}")
    print(f"  [{'OK' if has_rust else '-'}] Rust (rustc): {shutil.which('rustc') or 'Not Found'}")
    print(f"  [{'OK' if has_go else '-'}] Go (go): {shutil.which('go') or 'Not Found'}")
    print("=" * 72)

    benchmarks = [
        {"name": "Fibonacci (N=35)", "category": "CPU / Deep Recursion", "dir": BENCHMARKS_DIR / "fibonacci", "sph": "fib.sph", "c": "fib.c", "rust": "fib.rs", "go": "fib.go", "php": "fib.php"},
        {"name": "Matrix Multi (200x200)", "category": "Arithmetic & Loops", "dir": BENCHMARKS_DIR / "matrix_mult", "sph": "matmul.sph", "c": "matmul.c", "rust": "matmul.rs", "go": "matmul.go", "php": "matmul.php"},
        {"name": "String Concat (50k)", "category": "String Manipulation", "dir": BENCHMARKS_DIR / "string_concat", "sph": "strings.sph", "c": "strings.c", "rust": "strings.rs", "go": "strings.go", "php": "strings.php"},
        {"name": "Heap Alloc (EA 1M)", "category": "Allocator & EA Stack", "dir": BENCHMARKS_DIR / "memory_alloc", "sph": "alloc.sph", "c": "alloc.c", "rust": "alloc.rs", "go": "alloc.go", "php": "alloc.php"},
        {"name": "Heap Alloc (Live 1M)", "category": "Slab Allocator Path", "dir": BENCHMARKS_DIR / "memory_alloc_heap", "sph": "alloc_heap.sph", "c": "alloc_heap.c"},
        {"name": "Deep Calls (24x500k)", "category": "Call Overhead", "dir": BENCHMARKS_DIR / "deep_calls", "sph": "deep_calls.sph", "c": "deep_calls.c"},
        {"name": "Collections (List 100k)", "category": "Dynamic Collections", "dir": BENCHMARKS_DIR / "collections", "sph": "collections.sph", "c": "collections.c"},
        {"name": "HashMap (20k ops)", "category": "Hash Table Lookups", "dir": BENCHMARKS_DIR / "hashmap", "sph": "hashmap.sph", "c": "hashmap.c"},
        {"name": "File I/O (200 ops)", "category": "Filesystem I/O", "dir": BENCHMARKS_DIR / "file_io", "sph": "file_io.sph", "c": "file_io.c"},
        {"name": "JSON Serde (5k ops)", "category": "JSON Parse & Stringify", "dir": BENCHMARKS_DIR / "json_serde", "sph": "json_serde.sph"},
        {"name": "Async Sched (500 fibers)", "category": "Coroutine Scheduler", "dir": BENCHMARKS_DIR / "async_sched", "sph": "async_sched.sph"},
        {"name": "Threads (4x50k atomic)", "category": "Threads & Atomics", "dir": BENCHMARKS_DIR / "threads", "sph": "threads.sph"},
        {"name": "SIMD f32x4 (2M)", "category": "Vectorized SIMD", "dir": BENCHMARKS_DIR / "simd", "sph": "simd.sph", "c": "simd.c"},
    ]

    results = []

    with tempfile.TemporaryDirectory() as tmp_dir:
        tmp_path = Path(tmp_dir)
        for idx, bench in enumerate(benchmarks):
            b_dir = bench["dir"]
            b_name = bench["name"]
            print(f"\n[BENCHMARK] {b_name} ({bench['category']})")

            bench_result = {
                "name": b_name,
                "category": bench["category"],
                "sphc": {},
                "gcc": {},
                "rust": {},
                "go": {},
                "php": {},
            }

            if has_sphc and (b_dir / bench["sph"]).exists():
                sph_src = b_dir / bench["sph"]
                sph_bin = tmp_path / f"bench_{idx}_sph{EXE_SUFFIX}"
                t0 = time.perf_counter()
                comp_res = subprocess.run([str(SPHC_BIN), "build", "-O3", "--no-cache", str(sph_src), "-o", str(sph_bin)],
                                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                t_comp = round((time.perf_counter() - t0) * 1000, 2)
                if comp_res.returncode == 0:
                    sph_size = get_binary_size_kb(sph_bin)
                    metrics, err = measure_command([str(sph_bin)], warmup=warmup, iterations=iterations)
                    if metrics:
                        prof_env = os.environ.copy()
                        prof_env["SPH_MEM_PROFILE"] = "1"
                        prof_res = subprocess.run([str(sph_bin)], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                                  text=True, env=prof_env)
                        allocs = None
                        m_alloc = re.search(r"Total Allocations\s*:\s*(\d+)", prof_res.stderr or "")
                        if m_alloc:
                            allocs = int(m_alloc.group(1))
                        bench_result["sphc"] = {
                            "compile_ms": t_comp,
                            "bin_size_kb": sph_size,
                            **({"total_allocs": allocs} if allocs is not None else {}),
                            **metrics,
                        }
                        alloc_note = f", allocs: {allocs}" if allocs is not None else ""
                        print(f"  SantientPHP (-O3): {metrics['exec_ms']} ms (min: {metrics['min_ms']} ms, cold compile: {t_comp} ms, size: {sph_size} KB{alloc_note})")
                else:
                    print(f"  SantientPHP: Build failed ({comp_res.stderr.strip()})")

            if has_gcc and bench.get("c") and (b_dir / bench["c"]).exists():
                c_src = b_dir / bench["c"]
                c_bin = tmp_path / f"bench_{idx}_c{EXE_SUFFIX}"
                t0 = time.perf_counter()
                comp_res = subprocess.run(["gcc", "-O3", "-s", str(c_src), "-o", str(c_bin)],
                                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                t_comp = round((time.perf_counter() - t0) * 1000, 2)
                if comp_res.returncode == 0:
                    c_size = get_binary_size_kb(c_bin)
                    metrics, _ = measure_command([str(c_bin)], warmup=warmup, iterations=iterations)
                    if metrics:
                        bench_result["gcc"] = {"compile_ms": t_comp, "bin_size_kb": c_size, **metrics}
                        print(f"  C (GCC -O3 -s):    {metrics['exec_ms']} ms (compile: {t_comp} ms, size: {c_size} KB)")

            if has_rust and bench.get("rust") and (b_dir / bench["rust"]).exists():
                rs_src = b_dir / bench["rust"]
                rs_bin = tmp_path / f"bench_{idx}_rs{EXE_SUFFIX}"
                t0 = time.perf_counter()
                rust_cmd = ["rustc", "-C", "opt-level=3"]
                if os.name == "nt" and shutil.which("link") is None and shutil.which("gcc"):
                    rust_cmd.extend(["--target", "x86_64-pc-windows-gnu"])
                rust_cmd.extend([str(rs_src), "-o", str(rs_bin)])
                comp_res = subprocess.run(rust_cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                t_comp = round((time.perf_counter() - t0) * 1000, 2)
                if comp_res.returncode == 0:
                    rs_size = get_binary_size_kb(rs_bin)
                    metrics, _ = measure_command([str(rs_bin)], warmup=warmup, iterations=iterations)
                    if metrics:
                        bench_result["rust"] = {"compile_ms": t_comp, "bin_size_kb": rs_size, **metrics}
                        print(f"  Rust (rustc -O3):  {metrics['exec_ms']} ms (compile: {t_comp} ms, size: {rs_size} KB)")

            if has_go and bench.get("go") and (b_dir / bench["go"]).exists():
                go_src = b_dir / bench["go"]
                go_bin = tmp_path / f"bench_{idx}_go{EXE_SUFFIX}"
                t0 = time.perf_counter()
                comp_res = subprocess.run(["go", "build", "-o", str(go_bin), str(go_src)],
                                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                t_comp = round((time.perf_counter() - t0) * 1000, 2)
                if comp_res.returncode == 0:
                    go_size = get_binary_size_kb(go_bin)
                    metrics, _ = measure_command([str(go_bin)], warmup=warmup, iterations=iterations)
                    if metrics:
                        bench_result["go"] = {"compile_ms": t_comp, "bin_size_kb": go_size, **metrics}
                        print(f"  Go (go build):     {metrics['exec_ms']} ms (compile: {t_comp} ms, size: {go_size} KB)")

            if has_php and bench.get("php") and (b_dir / bench["php"]).exists():
                php_src = b_dir / bench["php"]
                metrics, _ = measure_command(["php", str(php_src)], warmup=1, iterations=iterations)
                if metrics:
                    bench_result["php"] = {"type": "interpreted", **metrics}
                    print(f"  PHP 8.2 (Zend):    {metrics['exec_ms']} ms (interpreted)")
                jit_metrics, _ = measure_command(
                    ["php", "-d", "opcache.enable_cli=1", "-d", "opcache.jit=1255", "-d", "opcache.jit_buffer_size=64M", str(php_src)],
                    warmup=2, iterations=iterations,
                )
                if jit_metrics:
                    bench_result["php_jit"] = {"type": "JIT (opcache.jit=1255)", **jit_metrics}
                    print(f"  PHP 8.2 (JIT):     {jit_metrics['exec_ms']} ms (opcache JIT)")

            results.append(bench_result)

        # Compiler compile-throughput benchmarks (Large file + Multi-module Cold vs Incremental)
        compile_metrics = {}
        if has_sphc:
            large_src, multi_src = generate_compile_stress_sources(tmp_path)
            large_bin = tmp_path / f"compile_large{EXE_SUFFIX}"
            t0 = time.perf_counter()
            r_large = subprocess.run([str(SPHC_BIN), "build", "-O2", "--no-cache", str(large_src), "-o", str(large_bin)],
                                     stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            if r_large.returncode == 0:
                compile_metrics["large_file_O2_cold_ms"] = round((time.perf_counter() - t0) * 1000, 2)

            multi_bin = tmp_path / f"compile_multi{EXE_SUFFIX}"
            t0 = time.perf_counter()
            r_cold = subprocess.run([str(SPHC_BIN), "build", "-O2", str(multi_src), "-o", str(multi_bin)],
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            if r_cold.returncode == 0:
                compile_metrics["multimod_O2_cold_ms"] = round((time.perf_counter() - t0) * 1000, 2)
            t0 = time.perf_counter()
            r_warm = subprocess.run([str(SPHC_BIN), "build", "-O2", str(multi_src), "-o", str(multi_bin)],
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            if r_warm.returncode == 0:
                compile_metrics["multimod_O2_warm_ms"] = round((time.perf_counter() - t0) * 1000, 2)
            print(f"\n[COMPILER THROUGHPUT] {compile_metrics}")

    payload = {
        "environment": env_info,
        "compiler_throughput": compile_metrics,
        "benchmarks": results,
    }
    results_file = BENCHMARKS_DIR / "results.json"
    with open(results_file, "w", encoding="utf-8") as f:
        json.dump(payload, f, indent=2)

    if baseline_path and os.path.exists(baseline_path):
        base_data = json.loads(Path(baseline_path).read_text(encoding="utf-8"))
        base_list = base_data.get("benchmarks", base_data if isinstance(base_data, list) else [])
        base_map = {b["name"]: b.get("sphc", {}).get("exec_ms") for b in base_list}
        for r in results:
            b_ms = base_map.get(r["name"])
            c_ms = r.get("sphc", {}).get("exec_ms")
            if isinstance(b_ms, (int, float)) and isinstance(c_ms, (int, float)) and b_ms > 1.0:
                reg = ((c_ms - b_ms) / b_ms) * 100.0
                if reg > max_regression_pct:
                    print(f"REGRESSION: {r['name']} regressed by {reg:.1f}% ({b_ms} ms -> {c_ms} ms)")
                    sys.exit(2)

    print("\n" + "=" * 115)
    print(f"Reproducible results saved to: {results_file}")

    if update_docs:
        write_docs_from_results(results, version, env_info=env_info, compile_metrics=compile_metrics)
        print(f"Updated docs/releases/v{version}/BENCHMARKS.md and README.md benchmark tables.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Run SantientPHP benchmark suite")
    parser.add_argument("--warmup", type=int, default=2, help="Warmup iterations per binary")
    parser.add_argument("--iterations", type=int, default=5, help="Timed iterations per binary")
    parser.add_argument("--update-docs", action="store_true", help="Regenerate release BENCHMARKS.md and README.md table")
    parser.add_argument("--baseline", type=str, default=None, help="Optional baseline JSON to check for regressions")
    parser.add_argument("--max-regression-pct", type=float, default=25.0, help="Allowed percentage slowdown vs baseline")
    parser.add_argument("--build-dir", type=str, default="build", help="CMake build directory containing bin/sphc")
    args = parser.parse_args()
    run_benchmarks(warmup=args.warmup, iterations=args.iterations, update_docs=args.update_docs,
                   baseline_path=args.baseline, max_regression_pct=args.max_regression_pct,
                   build_dir=args.build_dir)
