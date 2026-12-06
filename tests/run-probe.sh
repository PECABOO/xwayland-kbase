#!/bin/sh
# Runtime probe for the passthrough backend: start a headless weston,
# run the patched Xwayland under it, and exercise DRI3Open /
# PixmapFromBuffer / BufferFromPixmap with tests/dri3-probe.c.
#
# Usage: tests/run-probe.sh [path-to-Xwayland]
# Expects the deps prefix from build.sh for LD_LIBRARY_PATH.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
XWL=${1:-$ROOT/work/xserver/build/hw/xwayland/Xwayland}
DEPS=$ROOT/work/deps

export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/tmp/xwl-probe-xdg}
mkdir -p "$XDG_RUNTIME_DIR" && chmod 700 "$XDG_RUNTIME_DIR"

gcc -o /tmp/dri3-probe "$ROOT/tests/dri3-probe.c" -lxcb -lxcb-dri3

weston --backend=headless --socket=wl-probe --no-config --idle-time=0 &
WESTON_PID=$!
trap 'kill $WESTON_PID 2>/dev/null; pkill -x Xwayland 2>/dev/null; true' EXIT
sleep 2

# /dev/null stands in for /dev/mali0: DRI3Open only dups the node, and the
# probe's "dma-buf" is a memfd, so the plumbing is exercised end to end.
LD_LIBRARY_PATH=$DEPS/lib/x86_64-linux-gnu \
WAYLAND_DISPLAY=wl-probe XWL_DMABUF_PASSTHROUGH=1 XWL_KBASE_DEVICE=/dev/null \
    "$XWL" :99 -nolisten tcp -noreset &
sleep 2

DISPLAY=:99 /tmp/dri3-probe
