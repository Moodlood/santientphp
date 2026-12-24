# Security Policy

## Supported Versions

The following table lists which versions of SantientPHP are currently receiving security updates:

| Version | Status      |
| ------- | ----------- |
| 0.3.x   | [SUPPORTED] |
| 0.2.x   | [SUPPORTED] |
| < 0.2   | [EOL]       |

## Security Hardening Baseline (v0.3.0)

- **Shell-free compiler subprocess execution**: Assembler, linker, and git subprocesses execute directly via `CreateProcessW` / `execvp` (`argv` arrays) with strict validation on `-l` and `--sanitize` inputs.
- **Native binary hardening**: Windows PE outputs enable ASLR, High-Entropy VA, and DEP/NX (`--dynamicbase`, `--high-entropy-va`, `--nxcompat`); Linux ELF outputs enable `-pie`, full RELRO (`-Wl,-z,relro,-z,now`), and non-executable stack (`-Wl,-z,noexecstack` + `.note.GNU-stack`).
- **Heap integrity & HashDoS mitigation**: Slab and large-block headers include CSPRNG-seeded validation cookies and 64-entry delayed-free quarantine; dynamic associative arrays (`sph_array`) hash keys using CSPRNG-seeded SipHash-2-4.
- **HTTP/WebSocket & dependency supply chain**: Embedded server responses block CRLF header injection, enforce monotonic Slowloris read deadlines, seed WebSocket nonces/masks via OS CSPRNG, and `sph.lock` verifies tree hashes, SemVer bounds, and optional Ed25519 signatures offline.

## Reporting a Vulnerability

If you discover a security vulnerability in SantientPHP, please follow responsible disclosure guidelines:

1. **Do not** report security vulnerabilities via public GitHub issues.
2. Email the core maintainers directly or use GitHub's private vulnerability reporting feature if enabled.
3. Include detailed reproduction steps, example `.sph` source code, target platform, and compiler build flags.
4. We acknowledge reports within 48 hours and work with you to coordinate a security advisory and fix.

## Network & TLS Deployment Requirement

The embedded HTTP and WebSocket server engine (`libsph_net.a`, `std/web.sph`) currently operates over **plaintext TCP** and does **not** include native TLS/HTTPS termination. For any network-facing or untrusted-network deployment, bind the SantientPHP server to loopback (`127.0.0.1`) and place it behind a properly configured TLS-terminating reverse proxy (such as Nginx, Caddy, or Envoy).
