<p align="center">
  <img src="assets/logo.png" alt="SantientPHP (SPH) Logo" width="160" />
</p>

<h1 align="center">SantientPHP (SPH)</h1>

<p align="center">
  <a href="https://github.com/Moodlood/santientphp/actions/workflows/ci.yml"><img src="https://github.com/Moodlood/santientphp/actions/workflows/ci.yml/badge.svg" alt="CI" /></a>
  <a href="https://github.com/Moodlood/santientphp/releases/latest"><img src="https://img.shields.io/github/v/release/Moodlood/santientphp?logo=github&color=blue" alt="Latest Release" /></a>
  <a href="tests/"><img src="https://img.shields.io/badge/tests-6700%20passed%20(100%25)-brightgreen.svg" alt="Tests" /></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-MIT-blue.svg" alt="License: MIT" /></a>
  <a href="compiler/"><img src="https://img.shields.io/badge/compiler-C%2B%2B20-00599C?logo=c%2B%2B" alt="C++20" /></a>
  <a href="docs/compiler/architecture.md"><img src="https://img.shields.io/badge/platform-Windows%20%7C%20Linux-lightgrey.svg" alt="Platform" /></a>
  <a href="https://moodlood.github.io/santientphp/"><img src="https://img.shields.io/badge/playground-Try%20in%20Browser%20(WASM)-8957e5?logo=webassembly" alt="Try in Browser (WASM)" /></a>
</p>

<p align="center">
  <strong>An independent, native-compiled programming language combining PHP developer ergonomics with bare-metal performance, memory safety, and zero-dependency GUI compilation.</strong>
</p>

<p align="center">
  <a href="https://moodlood.github.io/santientphp/"><strong>Launch Interactive WebAssembly Playground &rarr;</strong></a> &nbsp;|&nbsp;
  <a href="ROADMAP.md"><strong>v0.3.0 Public Roadmap</strong></a> &nbsp;|&nbsp;
  <a href="https://github.com/Moodlood/santientphp/issues?q=is%3Aissue+is%3Aopen+label%3A%22good+first+issue%22"><strong>Good First Issues</strong></a>
</p>

---

## See SantientPHP in Action

### 1. Run & Inspect Native x86_64 Assembly (`sphc run` / `sphc inspect --asm`)

<p align="center">
  <img src="assets/demos/sphc_cli_run.gif" alt="SantientPHP sphc run and x86_64 assembly inspection demo" width="840" />
</p>

### 2. Real-Time IDE Diagnostics & Autocomplete (`sphc lsp`)

<p align="center">
  <img src="assets/demos/vscode_lsp_autocomplete.gif" alt="SantientPHP VS Code LSP autocomplete, hover, and live diagnostics demo" width="840" />
</p>

### 3. Zero-Dependency Native GUI Compilation (`sphc build --gui`)

<p align="center">
  <img src="assets/demos/native_gui_window.gif" alt="SantientPHP compiling and launching a zero-dependency native Win32 GUI window" width="840" />
</p>

> [!TIP]
> **Test SantientPHP in under 30 seconds without cloning or compiling:** Open the [**WebAssembly Playground**](https://moodlood.github.io/santientphp/) (built from `playground/` via Emscripten) to run `.sph` examples and inspect generated `x86_64` assembly, LLVM IR, and `SPHIR` directly in your browser.

---

## Key Features

- **Triple-Mode Programming Model**:
  - **Static Mode**: Deterministic static typing with value structs, enums, OOP classes, interfaces, and generics.
  - **Systems Mode & Bare-Metal FFI**: C-compatible structs (`#[repr(C)] struct`), C-compatible unions (`#[repr(C)] union`), typed raw pointers (`*T`, `ptr<T>`), compile-time `sizeof(T)`, Win64 FFI passing, native C callback function pointers (`&fn_name`), external library flags (`-l<lib>`, `-L<dir>`), and null-byte safe binary buffers (`ByteBuffer`).
  - **Dynamic PHP Compatibility Mode**: First-class `dynamic` values (`sph_value`), associative arrays (`sph_array`), loose coercions, PHP object models, WinHTTP/POSIX socket HTTP cURL (`http_code = 0` + `false` on transport failure), and SQLite PDO.
- **Native GUI & Hardware-Accelerated Rendering**:
  - **Native OS Controls**: Direct Win32 bindings on Windows and pure X11 + GLX + `epoll` backend on Linux (`runtime/gui/gui_x11.c`, zero GTK/Qt dependencies) with suppressed console window (`--gui`). Note: `sph_webview_create` is an unsupported stub in v0.3.x and returns `NULL` cleanly (embedded browser engine hosting is deferred beyond v0.3).
  - **SIMD Framebuffer Canvas**: 32-bit RGBA pixel surface accelerated by 128-bit SIMD vectors (SSE2/AVX) and OpenGL context support.
  - **Async EventLoop Fusion**: Non-blocking message pump integrated with cooperative Fiber coroutines and thread-safe UI task queues (`sph_gui_post_to_main`).
- **Hardware Concurrency & Networking**:
  - Native OS multi-threading (`Thread::spawn`, `thread_spawn`, `thread_join`), mutual exclusion locks (`Mutex`), and hardware atomic primitives (`AtomicI32`, `AtomicI64`, `AtomicBool`).
  - Cooperative coroutines (`async fn`, `await`, `Promise<T>`) backed by an integrated event loop runtime.
  - Built-in zero-dependency RFC 6455 WebSocket client with masking, ping/pong heartbeats, and SHA-1/Base64 handshake.
  - Embedded non-blocking HTTP & WebSocket server engine with `WSAPoll`/`epoll` socket multiplexing (plaintext only; deploy behind a TLS-terminating reverse proxy for network-facing services).
- **128-bit SIMD Acceleration**:
  - Hardware vector types (`f32x4`, `i32x4`, `f64x2`, `i64x2`) utilizing x86_64 SSE/AVX instruction sets alongside portable scalar fallbacks.
- **Dual Native Code-Generation & Advanced Optimizations**:
  - Direct x86_64 assembly code generator (`X86_64CodeGen`) with DWARF line tables and GNU Call Frame Information (CFI) for GDB debugging.
  - LLVM IR emitter (`LLVMEmitter`) with target data layout and triple normalization.
  - **Compare-Branch Fusion**: Emits conditional jumps (`cmp` + `jcc`) directly, bypassing intermediate `setcc`, register zero-extension, and stack reloads.
  - **Assembly Peephole Optimizer**: Eliminates redundant store-followed-by-load cycles and dead 64-bit register self-moves.
  - **Multi-Size Fast Slab Allocator & `Arc<T>`**: Thread-local 5-tier slab recycler (`32B`–`512B`) with lock-free cross-thread remote frees, TLS cleanup, magic canaries, and thread-safe `Arc<T>`.
  - **Amortized $O(1)$ String Appends**: Geometric buffer capacity doubling eliminating quadratic heap reallocation overhead.
- **Custom Typed IR & Optimization Pipeline**:
  - Verifiable intermediate representation (`SPHIR`).
  - Multi-pass optimizer: constant folding, algebraic simplifications, common subexpression elimination (CSE), dead-code elimination, control-flow optimization, and leaf function inlining.
- **Full Developer Ecosystem**:
  - **Code Formatter (`sphc fmt`)**: Indentation, operator alignment, and comment preservation.
  - **Documentation Generator (`sphc doc`)**: Extracts docblocks to GitHub Markdown or responsive, search-enabled standalone HTML.
  - **Package & Project Manager (`sphc new`, `sphc init`, `sphc pkg`)**: Project scaffolding and dependency tracking via `sph.toml`.
  - **Language Server Protocol (`sphc lsp`)**: Standalone JSON-RPC 2.0 LSP 3.17 engine providing real-time diagnostics, hover signatures, autocompletion, cross-file go-to-definition, prepareRename/rename, signature help, and symbol outlines.
  - **Health Diagnostics (`sphc doctor`)**: Local toolchain and system library verification.
  - **Visual Studio Code Extension**: Syntax highlighting, `.sph` file iconography, and integrated LSP client.

---

## What's New in v0.3.5

SantientPHP v0.3.5 finalizes and hardens the **v0.3.x** baseline across compiler, runtime, networking, compatibility, GUI, and developer tooling while preserving compatibility with existing features:

- **Compiler, Optimizer & Backend Parity**: Fixed CFG fingerprint ABA and dominance cache invalidation, `i32`/`u8`/`u16`/`u32` constant-folding wrapping and unsigned arithmetic, self-concatenation optimization aliasing (`s = s . s`), `x86_64` aggregate `sret` exclusion and unsigned/float branches, `LLVM` `sret` ABI and `returns_twice` `@sph_setjmp`, checked parser literal overflow, centralized `ImportResolver`, expanded `BorrowChecker` coverage, and 352-byte `sph_exception_frame` allocation.
- **Core Runtime & Async Hardening**: Fixed self-append string aliasing (`sph_string_append_len`), locked OS hazard pins (`[CORE-02]`), atomic cross-thread memory counters, `allow_url_fopen = Off` default (`sph.ini`), CSPRNG caching and `O_CLOEXEC`, Chrome trace escaping, Ed25519 canonical decoding, thread-local async event loops, `[ASYNC-01]` and `[ASYNC-02]` wakeup races, and `mprotect` fiber guard pages.
- **Networking, Compat & GUI Hardening**: Fixed HTTP framing/smuggling checks, `WSAPoll`/`poll` migration, WebSocket ping loops/fragmentation/UTF-8/`Sec-WebSocket-Accept` validation, handle provenance registry for `sph_array`/`sph_object`/`sph_pdo`/`sph_curl_handle`, `sph_curl_exec` returning `false` (`http_code = 0`) on transport failure with POSIX `http://` client support, `gui_canvas`/`gui_audio` safety, and clean `NULL` WebView stub without `WebView2Loader.dll` module leaks.
- **Stdlib, Config & Supply-Chain Tooling**: Synchronized `stdlib/{async,fs}.sph`, fail-closed `sph.lock` verification, URI percent-decoding in LSP, shell-free `Doctor` execution, ABI-complete incremental cache keys, and unified `0.3.5` configuration and packaging.

*(Previous releases: [v0.3.4 Defect Register](docs/releases/v0.3.4/DEFECT_REGISTER.md), [v0.2.2 Benchmark Analysis](docs/releases/v0.2.2/BENCHMARKS.md), and [v0.2.1 Release Notes](docs/release_notes/v0.2.1.md).)*
---

## Performance Benchmarks

SantientPHP is engineered for raw bare-metal execution speed. The repository includes an automated, reproducible multi-language benchmark suite (`tools/benchmarks/run_benchmarks.py`) testing across 5 languages: **SantientPHP (`sphc -O3`)**, **C (`gcc -O3`)**, **Rust (`rustc -O3`)**, **Go (`go build`)**, and **PHP 8.2 (Zend)**.

<!-- BENCHMARKS_START -->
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
<!-- BENCHMARKS_END -->

#### Workload Implementation & Fairness Notes

- **[Matrix Multi (200x200)](benchmarks/matrix_mult/)**: Evaluates integer arithmetic via a naive $O(N^3)$ triple-nested loop accumulating `total += (i * k + k * j)` over $200^3 = 8,000,000$ iterations without cache tiling, SIMD, or external BLAS. SantientPHP leverages loop-invariant code motion, Loop Strength Reduction (LSR), 4x inner-loop unrolling (`-O3`), algebraic factoring, register coalescing, and compare-branch fusion.
- **[String Concat (50k)](benchmarks/string_concat/)**: Evaluates iterative single-character appending (`s = s . "a"`, `s.push_str("a")`, `realloc`) across 50,000 iterations starting from an unpadded 5-byte string without preallocated capacity using amortized $O(1)$ geometric capacity doubling plus an MRU TLS cache and 1-byte suffix fast-path in `sph_string_append`.
- **[Fibonacci (N=35)](benchmarks/fibonacci/)**: Evaluates deep call-tree recursion with omitted frame pointers (`-O1+`), minimal callee-save registers, and direct immediate operands (`sub`/`cmp reg, imm`).
- **[Heap Alloc (1M items)](benchmarks/memory_alloc/)**: Evaluates loop-scoped escape analysis (`EscapeAnalysisPass`), which reuses a single entry-block stack slot across loop iterations when `Box::new` does not escape, alongside a 5-tier thread-local slab allocator (`32B`–`512B`) with lock-free remote-free reclamation.

### Reproducing Benchmarks

Run the automated benchmark suite from the repository root:

```powershell
python tools/benchmarks/run_benchmarks.py --update-docs
```

---

## Quick Start

### 1. Download Prebuilt Binaries (Recommended)

Precompiled standalone binaries and the official VS Code extension are available directly from **[GitHub Releases](https://github.com/Moodlood/santientphp/releases/latest)**:

- **Windows x64**: `santientphp-v0.3.0-windows-x64.zip`
- **Linux x64**: `santientphp-v0.3.0-linux-x64.tar.gz`
- **VS Code Extension**: `santientphp-0.3.0.vsix`

Extract the Windows archive and run `install.bat` (or `install.ps1`) to automatically configure `sphc.exe` in your system `PATH` and register file associations.

---

### 2. Or Build from Source

**Prerequisites**:
- C++20 compiler (GCC 14+ / Clang 17+ on MinGW-w64 or Linux)
- CMake 3.20+
- Ninja build system

```powershell
# Clone and build
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C build

# Verify full test suite (6,700 tests)
.\build\bin\sph_tests.exe
```

### 3. Install to System (Windows, Linux, macOS)

SantientPHP provides OS-aware installer and environment manager scripts that automatically audit your developer toolchain (C++20 compiler, CMake, Ninja, Git) and auto-install any missing prerequisites so developers never face missing dependencies:

- **Windows (One-Click Batch)**: Double-click or run `install.bat` (checks OS, auto-provisions missing resources via `winget`, and prompts for UAC elevation).
- **Windows (PowerShell)**: Run `powershell -ExecutionPolicy Bypass -File .\install.ps1` in an elevated terminal.
- **Linux & macOS (Bash)**: Run `chmod +x install.sh && ./install.sh` (detects Linux distro/Homebrew, auto-installs prerequisites via `apt`/`dnf`/`pacman`/`brew`, builds and installs to `/usr/local/bin`).

This configures:
- Primary location: `C:\Program Files\SantientPHP\` (Windows) or `/usr/local/` (Linux/macOS)
- Drive C alias: `C:\SantientPHP\` (NTFS directory junction on Windows)
- Executables & wrappers in `bin/`: `sphc`, `sph`, `santientphp`
- Precompiled modular runtimes in `lib/`: `libsph_core.a`, `libsph_async.a`, `libsph_net.a`, `libsph_compat.a`, `libsph_gui.a`, `libsph_runtime.a`
- Standard library modules, documentation, and examples
- PHP-like configuration: `sph.ini` (`sph.ini-development`, `sph.ini-production`)
- System `PATH` and `SPH_HOME` / `SANTIENTPHP_HOME` environment variables
- Windows Explorer `.sph` file association and context menu actions
- Registered in Windows **Installed Apps / Programs and Features**

To manage resources, repair, or uninstall at any time:
- On Windows: Run `uninstall.bat` or `uninstall.ps1` (OS-aware manager offering clean uninstallation, developer resource auto-installation, or repair).
- On Linux & macOS: Run `./uninstall.sh`.

### 4. Verify Your Toolchain

```powershell
.\build\bin\sphc.exe doctor
```

```text
SantientPHP Doctor [v0.3.0]
===========================
  [OK] Operating System: Microsoft Windows (x86_64)
  [OK] Host C/C++ Compiler (gcc): gcc 15.2.0
  [OK] Linker (ld): GNU ld 2.45.1
  [OK] Debugger (gdb): GNU gdb 17.1
  [OK] Version Control (git): git version 2.47.1
  [OK] Windows Native Subsystems: kernel32.dll, winhttp.dll, winsqlite3.dll
  [OK] SantientPHP Core Runtime: Precompiled runtime libraries present (libsph_runtime.a / libsph_core.a)
  [OK] SantientPHP Standard Library (stdlib/): Found at stdlib/
```

### 5. Run Your First Program

Run the bundled `examples/hello.sph` (or create your own):

```php
<?php

fn add(a: i32, b: i32): i32 {
    return a + b;
}

fn main(): i32 {
    let first: i32 = 100;
    let second: i32 = 200;
    let result = add(first, second);

    println(result);
    return 0;
}
```

> [!NOTE]
> `println(...)` is a built-in compiler intrinsic requiring no imports for quick primitive scalar printing. The standard library (`std/io.sph`) provides strongly-typed, formatted stream variants (`println_i32`, `println_f64`, `println_str`, `print_raw`) for granular control and library authoring.

Run immediately:

```powershell
sphc run examples/hello.sph
# Output: 300
```

Or build an optimized standalone executable:

```powershell
sphc build examples/hello.sph -O3 -o hello.exe
.\hello.exe
```

---

## Command-Line Interface (`sphc`)

| Command | Description |
| :--- | :--- |
| `sphc build [file.sph]` | Compiles source file to a native executable or object (`-l<lib>`, `-L<dir>`, `--gui` for windowed GUI) |
| `sphc run [file.sph]` | Compiles and executes in one step |
| `sphc check [file.sph]` | Validates syntax and semantic types without code generation |
| `sphc test [file.sph]` | Executes unit tests or runs the complete test suite |
| `sphc clean` | Cleans local compiler build artifacts and intermediate caches |
| `sphc inspect <file.sph>` | Inspects compiler pipeline stages (`--tokens`, `--ast`, `--ir`, `--asm`, `--llvm`) |
| `sphc fmt [file.sph]` | Formats source code in-place (`--check`, `--stdout`) |
| `sphc doc [file.sph]` | Generates API documentation (`--format=html\|md`, `-o <path>`) |
| `sphc lsp` | Launches Language Server Protocol engine over standard I/O |
| `sphc doctor` | Diagnoses host toolchains and system libraries |
| `sphc new <name>` | Scaffolds a new SantientPHP project structure |
| `sphc init` | Initializes `sph.toml` manifest in the current directory |
| `sphc pkg add <name>` | Adds a path (`--path=...`) or git (`--git=...`) dependency |
| `sphc pkg list` | Lists registered dependencies in `sph.toml` |
| `sphc targets` | Displays all supported host and cross-compilation target triples |

---

## Language Highlights

### 1. Value Structs & Enums
```php
<?php
struct Vector3 {
    x: i32,
    y: i32,
    z: i32,
}

enum State {
    Idle,
    Running,
    Finished,
}
```

### 2. Hardware SIMD Vectors (128-bit)
```php
<?php
let v1 = f32x4(1.0, 2.0, 3.0, 4.0);
let v2 = f32x4(5.0, 6.0, 7.0, 8.0);
let sum = v1 + v2;
let dot = sum.dot(sum);
```

### 3. Cooperative Async Coroutines
```php
<?php
async fn compute_async(val: i32): Promise<i32> {
    EventLoop::yield_now();
    return val * 2;
}
```

### 4. Deterministic Resource Cleanup (`defer`)
```php
<?php
fn process_buffer(): i32 {
    mut buffer = allocate_buffer(1024);
    defer free_buffer(buffer);

    return compute(buffer);
}
```

### 5. Dynamic PHP Compatibility & Boundary Conversions
```php
<?php
$data = ["language" => "SantientPHP", "speed" => "native"];
$data["version"] = 1.0;
echo "Name: " . $data["language"] . "\n";
var_dump($data);

// Seamless, checked boundary casts and unboxing intrinsics:
$count = 42;
let native_count: i32 = intval($count);
let casted: i32 = ($count as i32);
```

### 6. Systems FFI, C Structs, Unions & Sizing
```php
<?php
#[repr(C)]
struct MOUSEINPUT {
    dx: i32,
    dy: i32,
    mouseData: u32,
    dwFlags: u32,
    time: u32,
    dwExtraInfo: usize,
}

#[repr(C)]
union InputPayload {
    mi: MOUSEINPUT,
}

#[repr(C)]
struct INPUT {
    type: u32,
    payload: InputPayload,
}

extern "C" fn SendInput(cInputs: u32, pInputs: *INPUT, cbSize: i32): u32;

fn move_mouse(x: i32, y: i32): bool {
    let mi = MOUSEINPUT { dx: x, dy: y, mouseData: 0 as u32, dwFlags: 0x8001 as u32, time: 0 as u32, dwExtraInfo: 0 as usize };
    let payload = InputPayload { mi: mi };
    mut inp = INPUT { type: 0 as u32, payload: payload };
    return SendInput(1 as u32, &inp, sizeof(INPUT) as i32) == 1 as u32;
}
```

### 7. Binary Buffers (`ByteBuffer`) & Native Concurrency
```php
<?php
import "std/buffer.sph";
import "std/thread.sph";

fn worker(arg: *u8): *u8 {
    let buf = buffer_alloc(1024);
    buffer_set_u8(buf, 0, 0x42 as u8);
    buffer_set_u32_le(buf, 4, 1000 as u32);
    buffer_free(buf);
    unsafe { return 0 as *u8; }
}

fn main(): i32 {
    let m = mutex_create();
    mutex_lock(m);
    unsafe {
        let t = thread_spawn(&worker as *u8, 0 as *u8);
        mutex_unlock(m);
        thread_join(t);
    }
    mutex_destroy(m);
    return 0;
}
```

### 8. Native Standard Library (`stdlib/`)
```php
<?php
import "std/core.sph";
import "std/io.sph";
import "std/collections.sph";

fn main(): i32 {
    let r = range(0, 10);
    // std/io.sph provides strongly typed formatted I/O (println is also available as an intrinsic)
    println_i32(range_length(r)); // 10
    println_str("Standard library ready.");
    return 0;
}
```

---

## Editor Integration (VS Code)

The official Visual Studio Code extension is located in [editors/vscode](editors/vscode):
- Provides syntax highlighting, auto-closing pairs, and `.sph` file iconography.
- Automatically connects to `sphc lsp` for live diagnostics, autocompletion, hover docs, and symbol outlines.
- One-click commands for `sphc build`, `sphc run`, `sphc fmt`, and `sphc doctor`.

Install the packaged `.vsix` (from [GitHub Releases](https://github.com/Moodlood/santientphp/releases/latest)):
```powershell
code --install-extension santientphp-0.3.0.vsix
```

Or build and package from source:
```powershell
cd editors/vscode
npm install
npx @vscode/vsce package
code --install-extension santientphp-0.3.0.vsix
```

---

## Project Structure

```text
santientphp/
├── benchmarks/            # Reproducible multi-language benchmark workloads & results
├── compiler/              # Compiler frontend, AST, semantics, IR, and codegen
│   ├── ast/               # Structured AST node definitions and visitors
│   ├── codegen/           # Native x86_64 assembly, LLVM emitter, and Linker
│   ├── diagnostics/       # SourceSpan tracking and diagnostic reporting
│   ├── docgen/            # Docblock parser and HTML/Markdown generator
│   ├── doctor/            # Environment and toolchain health diagnostics
│   ├── formatter/         # AST-aware source code formatter
│   ├── ir/                # Custom typed intermediate representation (SPHIR)
│   ├── lexer/             # Token definitions and lexer
│   ├── lsp/               # Language Server Protocol 3.17 engine
│   ├── optimizer/         # Multi-pass IR optimization pipeline
│   ├── package/           # Project scaffolding and package manager
│   ├── parser/            # Recursive-descent parser
│   ├── semantic/          # Scopes, symbol tables, and semantic analyzer
│   ├── source/            # SourceManager and line-column mapping
│   ├── target/            # Target triples and platform abstractions
│   └── types/             # Static and dynamic type system
├── runtime/               # Modular C runtime libraries & Platform Abstraction Layer
│   ├── core/              # Memory allocators, arenas, Rc, strings, vectors, SIMD, ByteBuffer
│   ├── gui/               # Win32 native controls, SIMD RGBA canvas, event loop fusion
│   ├── async/             # Atomics, OS threads, mutexes, fibers, promises, and event loop
│   ├── net/               # Zero-dependency RFC 6455 WebSocket engine, framing, SHA-1
│   ├── compat/            # Dynamic sph_value, PHP arrays, PDO SQLite, cURL
│   └── pal.h              # Unified cross-platform OS abstraction (Win32 & POSIX)
├── stdlib/                # Normative native standard library (.sph modules)
│   ├── core.sph           # Math utilities, assertions, process exit
│   ├── buffer.sph         # Binary buffer manipulation (ByteBuffer)
│   ├── thread.sph         # OS multi-threading & Mutex synchronization
│   ├── io.sph             # Formatted console I/O
│   ├── fs.sph             # Filesystem operations and file handles
│   ├── collections.sph    # KeyValuePair, IntRange, range iterators
│   ├── async.sph          # Event loop yield, sleep_ms
│   ├── net.sph            # HTTP & RFC 6455 WebSocket client primitives
│   └── web.sph            # Embedded HTTP & WebSocket server engine
├── editors/               # IDE integrations
│   └── vscode/            # Official VS Code extension and LSP client
├── docs/                  # Language specification (1.0 Freeze), architecture, tutorials
├── examples/              # Positive language examples and feature demonstrations
├── tests/                 # 6,700 automated unit and integration tests (100% pass)
├── tools/                 # Compiler CLI and release packaging
│   ├── benchmarks/        # Automated multi-language benchmark suite runner
│   ├── sphc/              # Main compiler CLI driver
│   └── package_release.ps1 # Portable distribution packager
├── CMakeLists.txt         # Root build configuration
├── CONTRIBUTING.md        # Contribution guidelines and coding conventions
├── LICENSE                # MIT License
├── SECURITY.md            # Security policy and vulnerability disclosure
└── sph.toml               # Manifest configuration
```

---

## Documentation Index

- [Getting Started Tutorial](docs/tutorials/getting_started.md) - Build your first native app, SIMD physics, formatting, docgen.
- [Language Specification 1.0](docs/specification/sph_1.0_spec.md) - Formal grammar, types, memory model, semantics (syntax and grammar frozen at 1.0; reference compiler implementation currently at v0.3.0).
- [v0.2.2 Benchmark Analysis](docs/releases/v0.2.2/BENCHMARKS.md) - Loop-safe escape analysis, x86_64 instruction selection, modular linking, and benchmark results.
- [v0.2.1 Release Notes](docs/release_notes/v0.2.1.md) - Compiler reliability, runtime hardening, and v0.2.1 benchmarks.
- [v0.2.1 Engineering Deliverables](docs/releases/v0.2.1/) - Baseline, IR hardening, allocator hardening, and benchmark reports.
- [Compiler Architecture](docs/compiler/architecture.md) - Frontend, SPHIR IR, optimization passes, x86_64/LLVM codegen.
- [Standard Library Reference](docs/standard_library/core.md) - Core types, atomics, coroutines, SIMD vectors, memory models.
- [Standard Library Modules](docs/standard_library/modules.md) - Detailed API for `std/core`, `std/io`, `std/fs`, `std/collections`, `std/async`, `std/net`.
- [Contributing Guide](CONTRIBUTING.md) - Prerequisites, build steps, coding standards, PR workflow.
- [Public Roadmap (v0.3.0+)](ROADMAP.md) - Current v0.3.0 highlights and upcoming v0.4.0 macOS Cocoa/Metal GUI, native AArch64 codegen, package registry, and `wasm32-wasi` targets.
- [Security Policy](SECURITY.md) - Supported versions and vulnerability reporting.

---

## Contributing

Contributions, bug reports, and suggestions are welcome!
- Browse self-contained starter tasks labeled [**`good first issue`**](https://github.com/Moodlood/santientphp/issues?q=is%3Aissue+is%3Aopen+label%3A%22good+first+issue%22).
- Track upcoming **v0.3.0** milestones in [**ROADMAP.md**](ROADMAP.md).
- Read our [Contributing Guide](CONTRIBUTING.md) before opening a pull request.

---

## License

This project is licensed under the [MIT License](LICENSE).

