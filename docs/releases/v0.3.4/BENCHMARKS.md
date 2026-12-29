# SantientPHP v0.3.4 — Benchmark Results & Performance Analysis

**Document Status:** Automated Release Benchmark Report  
**Release:** SantientPHP v0.3.4  
**Date:** 2026-12-29
**Environment:** Windows-10-10.0.19045-SP0 | CPUs: 4 | GCC: `gcc (MinGW-W64 x86_64-ucrt-posix-seh, built by Brecht Sanders, r5) 15.2.0` | Rustc: `N/A` | Go: `go version go1.27.4 windows/amd64` | PHP: `PHP 8.2.12 (cli) (built: Oct 24 2023 21:15:15) (ZTS Visual C++ 2019 x64)`

**Source of Truth:** Generated directly from `benchmarks/results.json`

---

## 1. Execution, Compilation & Footprint Summary

### Execution Time (milliseconds, warmed median — lower is faster)

| Benchmark | Workload / Category | SantientPHP (-O3) | C (GCC -O3) | Rust (-O3) | Go (go build) | PHP 8.2 (Zend) | SPH vs PHP | SPH vs Rust |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| [**Fibonacci (N=35)**](benchmarks/fibonacci/) | CPU / Deep Recursion | **113.68 ms** | 61.37 ms | 80.55 ms | 150.62 ms | 6,700.54 ms | **58.9x faster** | 1.4x slower |
| [**Matrix Multi (200x200)**](benchmarks/matrix_mult/) | Arithmetic & Loops | **53.11 ms** | 16.29 ms | 20.13 ms | 27.57 ms | 689.15 ms | **13.0x faster** | 2.6x slower |
| [**String Concat (50k)**](benchmarks/string_concat/) | String Manipulation | **52.85 ms** | 18.05 ms | 20.25 ms | 26.61 ms | 177.22 ms | **3.4x faster** | 2.6x slower |
| [**Heap Alloc (EA 1M)**](benchmarks/memory_alloc/) | Allocator & EA Stack | **45.20 ms** | 28.66 ms | 22.15 ms | 20.14 ms | 427.11 ms | **9.4x faster** | 2.0x slower |
| [**Heap Alloc (Live 1M)**](benchmarks/memory_alloc_heap/) | Slab Allocator Path | **186.82 ms** | 115.84 ms | N/A | N/A | N/A | - | - |
| [**Deep Calls (24x500k)**](benchmarks/deep_calls/) | Call Overhead | **86.93 ms** | 24.25 ms | N/A | N/A | N/A | - | - |
| [**Collections (List 100k)**](benchmarks/collections/) | Dynamic Collections | **48.16 ms** | 17.82 ms | N/A | N/A | N/A | - | - |
| [**HashMap (20k ops)**](benchmarks/hashmap/) | Hash Table Lookups | **50.92 ms** | 19.97 ms | N/A | N/A | N/A | - | - |
| [**File I/O (200 ops)**](benchmarks/file_io/) | Filesystem I/O | **832.11 ms** | 966.02 ms | N/A | N/A | N/A | - | - |
| [**JSON Serde (5k ops)**](benchmarks/json_serde/) | JSON Parse & Stringify | **151.78 ms** | N/A | N/A | N/A | N/A | - | - |
| [**Async Sched (500 fibers)**](benchmarks/async_sched/) | Coroutine Scheduler | **172.27 ms** | N/A | N/A | N/A | N/A | - | - |
| [**Threads (4x50k atomic)**](benchmarks/threads/) | Threads & Atomics | **97.88 ms** | N/A | N/A | N/A | N/A | - | - |
| [**SIMD f32x4 (2M)**](benchmarks/simd/) | Vectorized SIMD | **68.42 ms** | 23.87 ms | N/A | N/A | N/A | - | - |

*Environment: Windows-10-10.0.19045-SP0 (4 logical CPUs). Warmed median across 5 runs. Generated automatically from `benchmarks/results.json` via `python tools/benchmarks/run_benchmarks.py --update-docs`.*

### Executable Binary Footprint & Single-File Compile Time (`-O3`)

| Benchmark | SantientPHP Binary | Compile Time (`-O3`) | C (`gcc -O3 -s`) Binary | Rust Binary | Go Binary |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **Fibonacci (N=35)** | **94.5 KB** | **570.2 ms** | 19.0 KB | 4946.0 KB | 2436.0 KB |
| **Matrix Multi (200x200)** | **95.0 KB** | **724.1 ms** | 18.5 KB | 4946.0 KB | 2435.5 KB |
| **String Concat (50k)** | **94.5 KB** | **666.4 ms** | 18.5 KB | 4946.8 KB | 2437.5 KB |
| **Heap Alloc (EA 1M)** | **94.5 KB** | **720.6 ms** | 18.5 KB | 4946.0 KB | 2436.0 KB |
| **Heap Alloc (Live 1M)** | **94.5 KB** | **615.0 ms** | 18.0 KB | N/A | N/A |
| **Deep Calls (24x500k)** | **94.5 KB** | **602.3 ms** | 18.0 KB | N/A | N/A |
| **Collections (List 100k)** | **95.0 KB** | **706.3 ms** | 18.5 KB | N/A | N/A |
| **HashMap (20k ops)** | **98.5 KB** | **810.1 ms** | 19.0 KB | N/A | N/A |
| **File I/O (200 ops)** | **95.5 KB** | **757.0 ms** | 18.5 KB | N/A | N/A |
| **JSON Serde (5k ops)** | **118.0 KB** | **5021.4 ms** | N/A | N/A | N/A |
| **Async Sched (500 fibers)** | **101.5 KB** | **1089.0 ms** | N/A | N/A | N/A |
| **Threads (4x50k atomic)** | **102.0 KB** | **1809.2 ms** | N/A | N/A | N/A |
| **SIMD f32x4 (2M)** | **95.0 KB** | **888.5 ms** | 18.0 KB | N/A | N/A |

### Compiler Throughput (`-O2` Cold vs Incremental Warm)

| Scenario | Cold (`--no-cache` / fresh) | Incremental Warm |
| :--- | :--- | :--- |
| 400-function single file | 1428.9 ms | - |
| 6-module workspace | 1573.6 ms | 835.34 ms |

---

## 2. Release Optimization Highlights (v0.3.4)

- **Zero-Waste `std/json.sph` & Owner-Local Slab Fast-Path:** Packed `JsonEdgeBuf` (replacing 3 separate edge lists per node), reusable scratch stack, pre-sized `stringify()`, and TLS owner-page slot cache (`SPH_OWNED_PAGE_SLOTS`) cut `json_serde` allocations from 140,000 to 30,000 and sped up `Heap Alloc (Live 1M)` to ~187 ms.
- **Cached Dominance, `GlobalDCEPass` & Inlining Hardening:** CFG-fingerprinted thread-local dominance/loop queries plus pre-inlining `GlobalDCEPass` cut `Collections` `-O3` cold compile from 7.88 s to 0.71 s and `HashMap` from 6.57 s to 0.81 s while eliminating `FunctionInliningPass` cross-function operand regressions.
- **Loop Factoring, `i64x2` SIMD & Config Engine:** Distributive factoring, affine closed-form folding, SSE2 `i64x2` reductions with `LLVMEmitter` parity, block-strided/zeroized SHA-256 + HMAC-SHA256, active `sph.ini` / `memory_limit` enforcement, and minified `esbuild` VS Code bundling.
