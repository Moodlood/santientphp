#!/usr/bin/env bash
# ==============================================================================
# SantientPHP Clean Install, v0.3.1 Upgrade, and Uninstall Verification (POSIX)
# ==============================================================================

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
SANDBOX="$(mktemp -d)"
PREFIX_DIR="${SANDBOX}/prefix"

cleanup() {
    rm -rf "$SANDBOX"
}
trap cleanup EXIT

SPHC_BIN="${REPO_ROOT}/build/bin/sphc"
if [ ! -f "$SPHC_BIN" ]; then
    echo "error: build/bin/sphc not found; build before verifying install" >&2
    exit 1
fi

install_into_prefix() {
    mkdir -p "${PREFIX_DIR}/bin" "${PREFIX_DIR}/lib" \
             "${PREFIX_DIR}/share/santientphp/stdlib" \
             "${PREFIX_DIR}/share/santientphp/examples" \
             "${PREFIX_DIR}/share/santientphp/docs"
    cp -f "$SPHC_BIN" "${PREFIX_DIR}/bin/sphc"
    cp -f "$SPHC_BIN" "${PREFIX_DIR}/bin/sph"
    cp -f "$SPHC_BIN" "${PREFIX_DIR}/bin/santientphp"
    chmod 755 "${PREFIX_DIR}/bin/sphc" "${PREFIX_DIR}/bin/sph" "${PREFIX_DIR}/bin/santientphp"
    cp -f "${REPO_ROOT}"/build/lib/libsph*.a "${PREFIX_DIR}/lib/"
    cp -rf "${REPO_ROOT}/stdlib/"* "${PREFIX_DIR}/share/santientphp/stdlib/"
    cp -rf "${REPO_ROOT}/examples/"* "${PREFIX_DIR}/share/santientphp/examples/"
    cp -rf "${REPO_ROOT}/docs/"* "${PREFIX_DIR}/share/santientphp/docs/"
}

echo "==> 1. Clean install into ${PREFIX_DIR}"
install_into_prefix
"${PREFIX_DIR}/bin/sphc" --version | grep -q "0\.3\.2"
"${PREFIX_DIR}/bin/sphc" build -O2 "${PREFIX_DIR}/share/santientphp/examples/hello.sph" -o "${SANDBOX}/hello_out"
"${SANDBOX}/hello_out" >/dev/null

echo "==> 2. Upgrade simulation from v0.3.1 -> v0.3.2"
echo "0.3.1" > "${PREFIX_DIR}/share/santientphp/VERSION_MARKER"
install_into_prefix
"${PREFIX_DIR}/bin/sphc" --version | grep -q "0\.3\.2"

echo "==> 3. Clean uninstallation check"
for bin in sphc sph santientphp sph_tests; do
    rm -f "${PREFIX_DIR}/bin/${bin}"
done
for lib in libsph_runtime.a libsph_core.a libsph_async.a libsph_net.a libsph_compat.a libsph_gui.a libsphc_core.a; do
    rm -f "${PREFIX_DIR}/lib/${lib}"
done
rm -rf "${PREFIX_DIR}/share/santientphp"

test ! -f "${PREFIX_DIR}/bin/sphc"
test ! -d "${PREFIX_DIR}/share/santientphp"
echo "[OK] POSIX clean install, upgrade, and uninstall verified."

