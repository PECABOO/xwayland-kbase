#!/bin/sh
# Build the patched Xwayland (DRI3 dma-buf passthrough) from pinned sources.
#
# Layout produced next to this script:
#   work/xserver/   upstream xserver at $XSERVER_COMMIT, with src/ copied in
#                   and patches/*.patch applied
#   work/deps/      locally built xorgproto / wayland / wayland-protocols,
#                   only built when the system copies are too old
#   work/xserver/build/hw/xwayland/Xwayland   the resulting binary
#
# Usage: ./build.sh [--clean]
set -eu

XSERVER_COMMIT=8e980b3dfd9de7c2a4a5425558478ae223d826e8
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
WORK=$ROOT/work
DEPS=$WORK/deps
# Deps are installed with -Dlibdir=lib so paths are arch-independent.
export PKG_CONFIG_PATH=$DEPS/lib/pkgconfig:$DEPS/share/pkgconfig:${PKG_CONFIG_PATH:-}

need() { ! pkg-config --atleast-version="$2" "$1" 2>/dev/null; }

build_dep() { # name url [extra meson args...]
    name=$1; url=$2; shift 2
    dir=$WORK/src-$name
    if [ ! -d "$dir" ]; then
        n=0
        until git clone -q --depth 1 "$url" "$dir"; do
            rm -rf "$dir"
            n=$((n+1))
            [ $n -ge 3 ] && { echo "clone failed: $url" >&2; exit 1; }
            echo "clone interrupted, retrying ($n/3)..." >&2
            sleep 2
        done
    fi
    if [ ! -d "$dir/build" ]; then
        meson setup "$dir/build" "$dir" -Dprefix="$DEPS" -Dlibdir=lib "$@" >/dev/null
    fi
    ninja -C "$dir/build" install >/dev/null
    echo "built dep: $name"
}

mkdir -p "$WORK" "$DEPS"

# Upstream master moves fast and raises its minimum versions regularly;
# build the small support libraries into a private prefix when needed.
if need xproto 7.0.34; then
    build_dep xorgproto https://gitlab.freedesktop.org/xorg/proto/xorgproto.git
fi
if need wayland-client 1.26.0; then
    build_dep wayland https://gitlab.freedesktop.org/wayland/wayland.git \
        -Ddocumentation=false -Dtests=false
fi
if need wayland-protocols 1.38; then
    build_dep wayland-protocols https://gitlab.freedesktop.org/wayland/wayland-protocols.git
fi

if [ "${1:-}" = "--clean" ]; then
    rm -rf "$WORK/xserver"
fi
# Fetch only the pinned commit (shallow) instead of the full history:
# the download is far smaller and much less likely to break mid-transfer
# on a phone network. Retried automatically; a partial or corrupt tree
# from an earlier attempt is discarded and refetched.
if ! git -C "$WORK/xserver" rev-parse -q --verify "$XSERVER_COMMIT^{commit}" >/dev/null 2>&1; then
    rm -rf "$WORK/xserver"
    mkdir -p "$WORK/xserver"
    git -C "$WORK/xserver" init -q
    git -C "$WORK/xserver" remote add origin https://gitlab.freedesktop.org/xorg/xserver.git
    n=0
    until git -C "$WORK/xserver" fetch -q --depth 1 origin "$XSERVER_COMMIT"; do
        n=$((n+1))
        [ $n -ge 3 ] && { echo "fetch failed: xserver@$XSERVER_COMMIT" >&2; exit 1; }
        echo "fetch interrupted, retrying ($n/3)..." >&2
        sleep 2
    done
    git -C "$WORK/xserver" checkout -q FETCH_HEAD
fi
cd "$WORK/xserver"
git checkout -q -- . 2>/dev/null || true

cp "$ROOT"/src/xwayland-dmabuf-pixmap.c "$ROOT"/src/xwayland-dmabuf-pixmap.h \
    hw/xwayland/
for p in "$ROOT"/patches/*.patch; do
    git apply "$p"
done

XSERVER_OPTS="-Dxwayland=true -Dxorg=false -Dxnest=false -Dxephyr=false
-Dxvfb=false -Dglamor=false -Dxwayland_dmabuf_passthrough=true
-Dglx=false -Dsystemd_logind=false -Ddpms=false"
if [ -d build ]; then
    # shellcheck disable=SC2086
    meson configure build $XSERVER_OPTS >/dev/null
else
    # shellcheck disable=SC2086
    meson setup build $XSERVER_OPTS
fi
ninja -C build hw/xwayland/Xwayland

echo
echo "Built: $WORK/xserver/build/hw/xwayland/Xwayland"
echo "Run with: LD_LIBRARY_PATH=$DEPS/lib XWL_DMABUF_PASSTHROUGH=1 XWL_KBASE_DEVICE=/dev/mali0"
