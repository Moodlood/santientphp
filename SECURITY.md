# Security Policy

## Supported Versions

The following table lists which versions of SantientPHP are currently receiving security updates:

| Version | Supported          |
| ------- | ------------------ |
| 1.0.x   | :white_check_mark: |
| 0.1.x   | :white_check_mark: |
| < 0.1   | :x:                |

## Reporting a Vulnerability

If you discover a security vulnerability in SantientPHP, please follow responsible disclosure guidelines:

1. **Do not** report security vulnerabilities via public GitHub issues.
2. Email the core maintainers directly or use GitHub's private vulnerability reporting feature if enabled.
3. Include detailed reproduction steps, example `.sph` source code, target platform, and compiler build flags.
4. We acknowledge reports within 48 hours and work with you to coordinate a security advisory and fix.

## Network & TLS Deployment Requirement

The embedded HTTP and WebSocket server engine (`libsph_net.a`, `std/web.sph`) currently operates over **plaintext TCP** and does **not** include native TLS/HTTPS termination. For any network-facing or untrusted-network deployment, bind the SantientPHP server to loopback (`127.0.0.1`) and place it behind a properly configured TLS-terminating reverse proxy (such as Nginx, Caddy, or Envoy).

