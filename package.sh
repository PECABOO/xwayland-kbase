#!/usr/bin/env bash
#
# package.sh — stage the built Xwayland into an install tree and,
# optionally, a .deb.
#
# Usage:
#   ./package.sh           stage into ./stage (runs ./build.sh first
#                          if the binary is missing)
#   ./package.sh deb       also produce a .deb next to this script
#
# Install layout (identical to what anland-mali's producer expects):
#   usr/lib/anland/xwayland-kbase/Xwayland.bin   the patched server
#   usr/lib/anland/xwayland-kbase/deps/lib/      private libs built
#   usr/lib/anland/xwayland-kbase/bin/Xwayland   launcher (packaging/)
set -euo pipefail

HERE=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
BIN=$HERE/work/xserver/build/hw/xwayland/Xwayland
STAGE=$HERE/stage
ROOT=$STAGE/usr/lib/anland/xwayland-kbase
VERSION=${XWL_VERSION:-1.0.0}

if [[ ! -x $BIN ]]; then
    echo "package: no built binary; running ./build.sh first" >&2
    bash "$HERE/build.sh"
fi
[[ -x $BIN ]] || { echo "package: build did not produce $BIN" >&2; exit 1; }

rm -rf "$STAGE"
mkdir -p "$ROOT/bin" "$ROOT/deps/lib"
cp "$BIN" "$ROOT/Xwayland.bin"
if [[ -d $HERE/work/deps/lib ]]; then
    cp -a "$HERE"/work/deps/lib/*.so* "$ROOT/deps/lib/" 2>/dev/null || true
fi
cp "$HERE/packaging/Xwayland" "$ROOT/bin/Xwayland"
chmod +x "$ROOT/bin/Xwayland" "$ROOT/Xwayland.bin"
echo "package: staged into $STAGE"

if [[ ${1:-} == deb ]]; then
    command -v dpkg-deb >/dev/null 2>&1 || {
        echo "package: dpkg-deb not found" >&2; exit 1; }
    arch=$(dpkg --print-architecture 2>/dev/null || echo arm64)
    pkgroot=$HERE/pkg-deb
    rm -rf "$pkgroot"
    mkdir -p "$pkgroot/DEBIAN"
    cp -a "$STAGE"/. "$pkgroot"/
    cat >"$pkgroot/DEBIAN/control" <<EOF
Package: anland-xwayland-kbase
Version: $VERSION
Architecture: $arch
Maintainer: eMoonT
Section: x11
Priority: optional
Depends: libc6, libxkbfile1, libxfont2, libxcvt0, libxshmfence1, libxau6, libxdmcp6, libfontenc1, libpixman-1-0, libdrm2
Description: Xwayland with DRI3 dma-buf passthrough for Mali kbase
 Xwayland patched with a DRI3 provider that wraps client dma-bufs
 directly (no DRM render node), for Mali GPUs reachable only as
 /dev/mali0 (Dimensity / Mali-G925, Anland stack). Installed under
 /usr/lib/anland/xwayland-kbase; prepend its bin/ directory to PATH
 before starting the compositor so xwayland-satellite launches this
 server instead of the distro one.
EOF
    out=$HERE/anland-xwayland-kbase_${VERSION}_${arch}.deb
    dpkg-deb --build "$pkgroot" "$out"
    echo "package: $out"
fi
