# xwayland-kbase

给 Xwayland 补上 **DRI3 dma-buf 直通**：在没有 DRM render node、GPU 只暴露为
`/dev/mali0`（mali_kbase CSF）的设备上，让 X11 的 GL/Vulkan 应用也能把自己渲染的
dma-buf 直接递给 X 服务器呈现。

目标场景：天玑 9400+ 上的 [Anland](https://github.com/eMoonT/anland-mali)
（Droidspaces + niri）。原生 Wayland 链路（PanVK 原生 WSI → linux-dmabuf → niri）
已经跑通，唯独 X11 应用死在 DRI3 上：原版 Xwayland 的 DRI3 实现锚在 glamor/GBM 的
DRM 设备上，本机根本没有 `/dev/dri`。症状包括 Mesa 的 `DRI3 not available`、
Godot 的 `None of the devices supports both graphics and present queues`，以及
Debian 版 Blender（X11-only 构建）无法使用。

## 思路

- **客户端不用改**：Alhkxsj/mesa fork 的 `PANVK_KBASE_DRI3=raw` 已经让它的 dri3
  loader 与 PanVK X11 WSI 不依赖 DRM 设备（用 `/dev/mali0` + 原始 dma-buf）。
- **服务器侧照 Lorie 的做法**：Termux:X11 的 Lorie DDX 证明了无 DRM 的 DRI3 完全
  可行——它只注册 xserver 标准的 `dri3_screen_info` 钩子，pixmap 直接包裹客户端
  传来的 fd，呈现端直接消费该缓冲，不经 GPU 拷贝、不需要改 xserver 核心。
- **本仓库做的事**：给上游 Xwayland 新增一个与 GBM 并列的 dma-buf 直通后端：
  `pixmap_from_fds` 只存 fd 不做 GBM 导入，窗口呈现时用 linux-dmabuf 把同一块
  dma-buf 包装成 wl_buffer 交给合成器。Anland 本体（daemon/consumer/producer）
  零改动，补丁版 Xwayland 直接替换 xwayland-satellite 现在拉起的原版二进制。

数据流（目标态）：

```
X 应用 ──DRI3 PixmapFromBuffer(dma-buf)──► Xwayland（直通后端）
    ──wl_buffer(linux-dmabuf)──► xwayland-satellite ──► niri
    ──► Anland producer/consumer ──► 手机屏幕
```

## 状态

M0（后端骨架）已完成并本地验证，设计与里程碑见 [docs/design.md](docs/design.md)：

- **M0 后端骨架 ✅**：可编译、`XWL_DMABUF_PASSTHROUGH=1` 选中启动、
  DRI3 1.2 已通告，DRI3Open/PixmapFromBuffer/BufferFromPixmap 探针全过
- **M1 直通打通 ✅（服务器侧）**：直通 pixmap 经 linux-dmabuf 包成
  wl_buffer、Present flip 门槛通过、complete/idle 闭环在本地双模式验证；
  真实 GPU 缓冲的导入与出画在 M2 真机验证
- **M2 真机应用 ✅（2026-12-06，天玑 9400+ / Mali-G925）**：经
  xwayland-satellite + niri + Anland 全链路实测——glmark2-es2 持续
  动画（首场景 5441 FPS）、vkcube 旋转正常、Godot 4.3 编辑器与运行
  时（X11 + Vulkan）完整出画、GLX 直通 zink 上下文可用（glxinfo
  验证）。Chromium（X11）例外：GPU 进程数秒后 PanVK 设备丢失、
  反复崩溃后被 Chromium 禁用 GPU（软件渲染可正常浏览）；问题在
  mesa-kbase fork 的 X11 WSI 层（多表面 + 交换链 churn + 内存
  压力），非本后端缺陷。Chromium 的可用姿势是 Wayland +
  ANGLE Vulkan 后端（--use-angle=vulkan），WebGL 可正常激活。呈现定版为**拷贝路径**（`XWL_KBASE_NO_FLIP=1`）：satellite
  对零拷贝转发的 dmabuf 缓冲从不释放，flip 会饿死客户端；pixmap
  带 CPU 映射后走 Present 拷贝路径则循环通畅。DRI3Open 默认回
  BadMatch（与 Lorie 一致，fork 的 EGL 才走 raw 分支；
  `XWL_KBASE_OPEN_DEVICE=1` 可改回发 fd）。Blender(GL)
  能启动并渲染对话框，但完整启动被 PanVK 的顶点级 SSBO 上限
  （GL_MAX_VERTEX_SHADER_STORAGE_BLOCKS=0，Mali 分块架构限制）
  挡住，属驱动层问题、与本链路无关
- **M3 打磨 ✅（2026-12-06，本地验证）**：private key 改为无条件
  注册（后端关闭时分发查询不再断言崩溃，负对照通过）；DRI3Open
  定版为默认 BadMatch；移除从未生效的 slack 保护页；探针套件全过
  （pixman/GL 探针、拷贝压力 12/12、flip 连环 15/15）。fence 语义
  与 resize 维持现状（真机已证稳定）

## 构建与验证

```sh
./build.sh              # 拉取 pin 住的上游 xserver、注入后端、打补丁、编译
tests/run-probe.sh      # headless weston 下跑 DRI3 探针（tests/dri3-probe.c）
```

仓库布局：`src/` 是后端源码（构建时拷入上游 `hw/xwayland/`），
`patches/` 是对上游的最小集成补丁（meson 选项 + 屏幕初始化挂钩，
pin 在 xserver `8e980b3d`），`build.sh` 负责组装。

## 启动器

发布包里的 `Xwayland` 是个 bash 包装脚本（`packaging/Xwayland`），除了设置
`XWL_DMABUF_PASSTHROUGH` / `XWL_KBASE_DEVICE` / `XWL_KBASE_NO_FLIP`，还做了三件
防死锁的事：

```bash
unset DISPLAY                 # Xwayland 从 argv 取 display，从不读 $DISPLAY
export NODEVICE_SELECT=1      # 不让 device_select 层探测 X11
exec -a Xwayland "$ROOT/Xwayland.bin" "$@"   # 保留 argv[0]，同层据此跳过探测
```

原因：合成器会带 `DISPLAY=:0` 启动 Xwayland；glamor 经 Zink/Vulkan 初始化时，
`VK_LAYER_MESA_device_select` 会 `xcb_connect(":0")` 连到 Xwayland 自己还没初始化
的监听 socket，直接死锁——日志里什么都不会出现。用 bash 而不是 `sh`，是因为
`exec -a` 不是 POSIX，dash（Debian/Ubuntu 的 `/bin/sh`）不支持。

## 参考

- 上游 xserver：`dri3/`、`hw/xwayland/xwayland-glamor-gbm.c`、
  `hw/xwayland/xwayland-dmabuf.c`、`hw/xwayland/xwayland-present.c`
- termux/termux-x11 的 Lorie DDX：`lorie/src/main/cpp/lorie/xserver/InitOutput.c`
- Alhkxsj/mesa（pin `94381072`）的 kbase 客户端行为
