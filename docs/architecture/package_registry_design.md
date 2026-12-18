# SantientPHP Package Registry, Security & Incremental Cache Design

**Status:** Phase 7 Architecture Specification (`v0.3.0` Prerequisite)

---

## 1. Lockfile & Dependency Integrity (`sph.lock`)

1. **Cryptographic Digest:** All `sph.lock` checksums use FIPS 180-4 SHA-256 (`Lockfile::computeSha256`) over sorted relative paths, file lengths, and file contents (`computeDirSha256`), excluding `.git/`.
2. **Transport Security:** `PackageManager::restoreDependencies` enforces encrypted transport (`https://`, `ssh://`, `git@`) or explicit local `file://`/path sources, rejecting unencrypted `git://` and `http://` schemes.
3. **SemVer Resolution (`compiler/package/SemVer.hpp`):** `SemVer` and `VersionReq` (`^`, `~`, `>=`, `<`) govern version selection before writing `sph.lock`.

## 2. Public Registry Threat Model (Required Before `sphc pkg publish`)

Before enabling a public package registry:
- **Signed Artifacts:** Every published tarball MUST include a detached Ed25519 signature + SHA-256 manifest verified offline by `sphc pkg`.
- **Immutable Releases:** Published `(name, version)` pairs cannot be overwritten; yanking marks metadata without breaking existing `sph.lock` checksums.
- **2FA & Scoped Tokens:** Publishing requires hardware/TOTP 2FA and scoped CI tokens; zero install-time arbitrary shell scripts (`postinstall` hooks are prohibited).

## 3. Incremental SPHIR Compilation Cache Design

To scale multi-module builds:
- **Cache Key:** `SHA256(normalized_source + imported_transitive_hashes + sphc_version + target_triple + opt_level + check_bounds_flag)`.
- **Cached Artifact:** Serialized verified `SPHIR` module (`.sphir`) stored under `.sph_cache/<key>.sphir` alongside emitted `.o` object files.
- **Invalidation:** Any change to source text, imported `.sph` signatures, `sph.toml` flags, or compiler binary hash invalidates only affected downstream modules.
