# SantientPHP Public Roadmap

This roadmap tracks major compiler, runtime, standard library, and ecosystem milestones for **SantientPHP (`sphc`)**.

> **Want to contribute?** Check out our [`good first issue`](https://github.com/Moodlood/santientphp/issues?q=is%3Aissue+is%3Aopen+label%3A%22good+first+issue%22) tasks and [CONTRIBUTING.md](CONTRIBUTING.md).

---

## v0.2.2 (Current Release)

- Loop-scoped escape analysis & stack slot reuse (`EscapeAnalysisPass`)
- x86_64 immediate operand folding, 3-operand `lea` lowering, frame-pointer omission (`-O1+`), LSRA Phi coalescing, Loop Strength Reduction, and 4x loop unrolling (`-O3`)
- Multi-size thread-local slab allocator (`32B`–`512B`) with lock-free cross-thread reclamation and atomic `Arc<T>`
- Selective modular runtime linking (`libsph_core.a`, `libsph_async.a`, `libsph_compat.a`, `libsph_net.a`, `libsph_gui.a`)
- Zero-dependency Linux X11 + GLX + `epoll` native GUI backend (`runtime/gui/gui_x11.c`)
- Sanitizer CI (`ASan+UBSan`, `TSan`, `xvfb-run` GUI smoke) and differential IR/codegen fuzzer (`sph_diff_fuzz`)
- Cross-file LSP `definition`, `prepareRename`/`rename`, `signatureHelp`, and `sph.lock` git commit pinning

---

## v0.3.0 — Platform Parity, Native AArch64 & Package Registry

### 1. macOS Native Cocoa / Metal GUI Backend
- Implement `runtime/gui/gui_macos.m` using AppKit (`NSWindow`, `NSButton`, `NSTextField`) and Metal/CoreGraphics framebuffer presentation with zero third-party GUI frameworks.
- Expose unified `std/gui.sph` controls (`window_create`, `button_create`, `canvas_create`, `gui_pump`) across Windows Win32, Linux X11/GLX, and macOS Cocoa.
- Enable macOS ARM64 (`macos-latest`) build, test, and GUI smoke matrix in `.github/workflows/ci.yml`.

### 2. Native `AArch64` Direct Code Generator
- Add `compiler/codegen/aarch64/AArch64CodeGen` implementing AAPCS64 calling conventions for Apple Silicon (`aarch64-apple-darwin`) and Linux ARM64 (`aarch64-unknown-linux-gnu`) alongside `LLVMEmitter`.
- Extend `sph_diff_fuzz` and backend parity tests to validate ARM64 instruction selection against x86_64.

### 3. Package Registry & SemVer Dependency Resolution
- Extend `sphc pkg` (`compiler/package/PackageManager.cpp`) with registry search/publish commands (`sphc pkg search`, `sphc pkg publish`), transitive SemVer constraint solving (`compiler/package/SemVer.hpp`), and SHA-256 integrity hashes recorded in `sph.lock`.

### 4. WebAssembly Compilation Target (`--target wasm32-wasi`)
- Emit WebAssembly / WASI modules from verified SPHIR so `.sph` programs can compile directly to `.wasm` binaries for browser and edge runtimes.

### 5. Developer Tooling & Incremental Compilation
- **Debug Adapter Protocol (`sphc dap`)**: First-class breakpoint, variable inspection, and stepping inside VS Code using DWARF / CFI metadata.
- **Incremental SPHIR Cache**: Content-hashed module compilation cache to accelerate multi-file rebuilds.

---

## v0.4.0 — Generics Specialization & Async Ecosystem (Exploratory)

- Full monomorphization and trait/interface dispatch optimizations across generic containers (`Vec<T>`, `HashMap<K, V>`, `Channel<T>`)
- Structured concurrency (`TaskGroup`), work-stealing async executor, and TLS/HTTPS client/server primitives
- Self-hosted tooling benchmarks (`sphc` components written in `.sph`)

