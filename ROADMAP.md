# SantientPHP Public Roadmap

This roadmap tracks major compiler, runtime, standard library, and ecosystem milestones for **SantientPHP (`sphc`)**.

> **Want to contribute?** Check out our [`good first issue`](https://github.com/Moodlood/santientphp/issues?q=is%3Aissue+is%3Aopen+label%3A%22good+first+issue%22) tasks and [CONTRIBUTING.md](CONTRIBUTING.md).

---

## v0.3.0 (Current Release) -- Optimization, Memory Management, Security & Tooling

- Zero-atomic TLS slab allocator fast-path, slab-backed `Rc<T>`/`Arc<T>`/`Weak<T>`, empty chunk OS reclamation, 64-bit overflow-checked headers, CSPRNG heap cookies, and lock-free MSB-tagged dynamic `SphValue`
- Shell-free `Process::run` (`CreateProcessW`/`execvp`) subprocess spawning, PE ASLR/DEP/NX + ELF PIE/RELRO/NX hardening, CSPRNG-seeded SipHash-2-4 runtime maps, HTTP/WebSocket CRLF + Slowloris hardening, and offline Ed25519 + SemVer `sph.lock` verification
- SPHIR $O(N)$ def-use index, `BoundsCheckEliminationPass`, `GVNPass`, `StringConcatOptPass`, `ArcRcElisionPass`, `LoopVectorizePass`, `X86_64CodeGen` shrink-wrapping, internal 6-GPR `fastcc`, SIB `[base + idx*scale + disp]` folding, and `.sph_cache` incremental `.sphir`/`.o` builds
- Developer tooling: `sphc lint` (`L001`-`L008`, SARIF/JSON), `sphc profile` (`--profile-time`/`--profile-mem`, Chrome Trace), `sphc dap` (GDB MI2), LSP `references`/`codeAction`/`inlayHint`/`formatting`, and VS Code extension `0.3.0`
- Standard library fixes (`DEF-022` fixed-Huffman DEFLATE and `DEF-023` BMP/TGA/PNG & JSON) with full `tests/sph` pass and CI LeakSanitizer (`detect_leaks=1`) + coverage

---

## v0.4.0 -- Platform Parity, Native AArch64 & Package Registry

### 1. macOS Native Cocoa / Metal GUI Backend
- Implement `runtime/gui/gui_macos.m` using AppKit (`NSWindow`, `NSButton`, `NSTextField`) and Metal/CoreGraphics framebuffer presentation with zero third-party GUI frameworks.
- Expose unified `std/gui.sph` controls across Windows Win32, Linux X11/GLX, and macOS Cocoa.
- Enable macOS ARM64 (`macos-latest`) build, test, and GUI smoke matrix in `.github/workflows/ci.yml`.

### 2. Native `AArch64` Direct Code Generator
- Add `compiler/codegen/aarch64/AArch64CodeGen` implementing AAPCS64 calling conventions for Apple Silicon (`aarch64-apple-darwin`) and Linux ARM64 (`aarch64-unknown-linux-gnu`) alongside `LLVMEmitter`.
- Extend `sph_diff_fuzz` and backend parity tests to validate ARM64 instruction selection against x86_64.

### 3. Hosted Package Registry & WebAssembly Compilation Target (`--target wasm32-wasi`)
- Hosted registry search/publish commands (`sphc pkg search`, `sphc pkg publish`) paired with SemVer + Ed25519 trust stores.
- Direct `.wasm` WASI emission from verified SPHIR for browser and edge runtimes.

---

## v0.5.0 -- Generics Specialization & Async Ecosystem (Exploratory)

- Full monomorphization and trait/interface dispatch optimizations across generic containers (`Vec<T>`, `HashMap<K, V>`, `Channel<T>`)
- Structured concurrency (`TaskGroup`), work-stealing async executor, and TLS/HTTPS client/server primitives
