# blit-bench — GPU dma-buf blit vs CPU memcpy

`blit-bench.c` answers one question before anyone tries to turn the present
copy path (`present_copy_region` → `fb CopyArea`, a plain CPU memcpy of the
client's dma-buf) into a GPU blit: **is a GPU blit actually faster here?**

It allocates two dma-bufs from `/dev/dma_heap/system`, imports them as
EGLImages on a surfaceless EGL display the same way the compositor brings up
EGL on mali_kbase, and times `glBlitFramebuffer` from one to the other against
a CPU memcpy of the same buffer, from 800x600 up to 3000x2120.

## Result on Mali-G925 / PanVK kbase / Zink: **CPU memcpy wins, do not do this**

Measured (Dimensity 9400+ / Mali-G925-Immortalis MC12, Mesa 26.3.0-devel
PanVK through Zink):

| size | CPU memcpy | GPU blit |
|---|---|---|
| 800x600 (1.83 MB) | 0.072 ms (25.0 GB/s) | 0.238 ms (7.5 GB/s) |
| 1280x720 (3.52 MB) | 0.142 ms (24.2 GB/s) | 0.322 ms (10.7 GB/s) |
| 1920x1080 (7.91 MB) | 0.442 ms (17.5 GB/s) | 0.601 ms (12.8 GB/s) |
| 2560x1440 (14.06 MB) | 0.758 ms (18.1 GB/s) | 1.168 ms (11.8 GB/s) |
| 3000x2120 (24.26 MB) | 1.441 ms (16.4 GB/s) | 1.543 ms (15.4 GB/s) |

memcpy is faster at every size — 3x at small sizes, and at the largest size it
only closes to 16.4 vs 15.4 GB/s without ever beating memcpy. Zink is
GL-on-Vulkan, so `glBlitFramebuffer` runs the whole GL → Vulkan → PanVK
pipeline plus GPU launch/sync overhead, which is slower than plain DDR memcpy
(16-25 GB/s) on this SoC.

**Conclusion: replacing the copy path's memcpy with a GPU blit is a dead end.**
The copy path is already the fastest way to move the buffer on this device.

This is why `xwayland-kbase` keeps the copy path (`XWL_KBASE_NO_FLIP=1`) and no
GPU-blit integration was written.

## Build & run

```sh
gcc -O2 -o blit-bench blit-bench.c \
  -I$MESA_SRC/include -I/usr/include/libdrm \
  /usr/lib/libEGL.so.1 /usr/lib/libGLESv2.so.2 -l:libdrm.so.2
```

`$MESA_SRC` is a Mesa source tree (its `include/` has the EGL/GLES headers;
the distro Mesa that would provide them is replaced by mesa-panvk-kbase).

```sh
MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink \
PANVK_KBASE_DEVICE=/dev/mali0 PANVK_KBASE_WSI_NATIVE=1 PANVK_KBASE_DRI3=raw \
VK_DRIVER_FILES=/usr/share/vulkan/icd.d/panfrost_kbase_icd.aarch64.json \
./blit-bench
```
