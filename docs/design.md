# 设计文档 v0.1（2026-12-06）

路线 A：给 Xwayland 适配面向 mali_kbase 的 DRI3 dma-buf 直通后端。
本文所有源码结论均来自实际阅读（上游 xserver master @ 2026-12-06、
termux-x11 当前主线、Alhkxsj/mesa pin `94381072`），不是推测。

## 1. 问题

- 目标设备天玑 9400+：GPU 只通过厂商 mali_kbase（CSF）暴露为 `/dev/mali0`，
  **没有 DRM render node、没有 `/dev/dri`**。
- 原生 Wayland 路径已通：PanVK 原生 WSI 分配 Mali dma-buf，niri 经
  linux-dmabuf 导入呈现（glmark2 2494 分、Godot Vulkan Mobile 均已真机验证）。
- X11 路径死：原版 Xwayland 的 DRI3 锚在 glamor/GBM 上（见 §2.2），
  xwayland-satellite 只是代理、补不上设备这一环。Debian 版 Blender 是
  X11-only 构建，直接受害；Godot 的 X11 后端 Vulkan 也死在 present queue。
- 客户端已就绪：fork Mesa 的 `PANVK_KBASE_DRI3=raw` 使其 dri3 loader 与
  PanVK X11 WSI 不依赖 DRM 设备节点。**只缺服务器侧。**

## 2. 源码调研结论

### 2.1 xserver 核心的 DRI3 是 DDX 无关的

`dri3/dri3.c`、`dri3/dri3_request.c`、`dri3/dri3_screen.c` 实现协议本体；
一切设备相关行为都在 `dri3_screen_info_rec`（`dri3/dri3.h`，
`DRI3_SCREEN_INFO_VERSION` 为 4）里，由 DDX 通过 `dri3_screen_init()` 注册。

细节：provider 没给 `open`/`open_client` 钩子时，`dri3_open()`
（dri3_screen.c）直接返回 `BadMatch`，即 DRI3Open 必然失败。

### 2.2 现版 Xwayland 的 DRI3 全部锚在 GBM/DRM 上

`hw/xwayland/xwayland-glamor-gbm.c`：

- `xwl_dri3_info`（约 1242 行起）：`.pixmap_from_fds = glamor_pixmap_from_fds`，
  内部是 `gbm_bo_import(GBM_BO_IMPORT_FD[_MODIFIER])`——pixmap 的后备存储
  必须是目标 DRM 设备上的 GBM bo；
- `xwl_dri3_open_client`（约 710 行）：打开 `xwl_gbm->device_name` 并走
  wl_drm magic 认证（或直接回 render node fd）；
- DRI3 syncobj 支持（`xwl_dri3_syncobj` 等）全部是 `drmSyncobj*` ioctl，
  打在 `xwl_gbm->drm_fd` 上；
- 设备本身来自合成器的 wl_drm / linux-dmabuf feedback 的主设备。

没有 DRM 设备 ⇒ 以上全部无法初始化，Xwayland 退回 shm 软件模式
（这正是目前 X 应用"能显示但没 GPU"的状态）。

### 2.3 Lorie（Termux:X11）：无 DRM 的 DRI3 不需要改核心

termux-x11 的 DDX 在 `lorie/src/main/cpp/lorie/`，其中
`lorie/xserver/InitOutput.c`（1242 行）注册：

```c
static dri3_screen_info_rec lorieDri3Info = {
    .version = 2,
    .fds_from_pixmap = FalseNoop,
    .pixmap_from_fds = loriePixmapFromFds,
    .get_formats = lorieGetFormats,
    .get_modifiers = lorieGetModifiers,
    .get_drawable_modifiers = FalseNoop
};
```

要点：

- **没有 open 钩子**：它的客户端就是 raw 模式 Mesa，容忍 DRI3Open 失败，
  客户端自己开 `/dev/mali0`（或 kgsl）；
- `loriePixmapFromFds` 按 modifier 区分"原始可 mmap 的 fd"与"经 socket 传的
  AHardwareBuffer"，pixmap 私有数据用 `LorieBuffer_wrapFileDescriptor`
  直接包裹客户端 fd（见 `lorie/buffer.c`），服务器不做任何导入/拷贝；
- 呈现由 Lorie 合成器直接消费该缓冲；
- 它对上游 xserver 的补丁集 `patches/xserver.patch`（417 行）**不含任何
  dri3 改动**——核心协议层原样可用。

## 3. 方案：Xwayland dma-buf 直通后端

在 `hw/xwayland` 新增与 GBM 并列的后端（暂名 `xwayland-dmabuf-pixmap.c`，
或并入 `xwayland-dmabuf.c`），构建选项与运行时开关各留一个
（如 meson 选项 + env `XWL_DMABUF_PASSTHROUGH=1`）；启用时注册自己的
`dri3_screen_info_rec`，且窗口呈现走直通路径。其余部分（输入、选择、
输出、普通 pixmap 的 fb/shm 回退）保持现状，glamor 后端不受影响。

钩子逐项设计：

| 钩子 | 实现 |
|---|---|
| `open_client` | 返回 `dup(/dev/mali0)`，路径可由 env `XWL_KBASE_DEVICE` 覆盖；不做 wl_drm 认证。比 Lorie 多这一步：raw 客户端忽略其语义，但能让更多客户端走通 loader 阶段（约 10 行，值得做） |
| `pixmap_from_fds` | 只接受 `num_fds == 1`；把 dma-buf fd、宽高、stride、offset、modifier 存入 pixmap 私有结构（参照 LorieBuffer 的包裹方式），**不做 GBM 导入** |
| `fds_from_pixmap` | 对直通 pixmap 返回其 dma-buf 的 dup；普通 pixmap 失败 |
| `get_formats` / `get_modifiers` | 最小集合：XRGB8888 / ARGB8888，modifier 只通告 LINEAR 与 INVALID（PanVK kbase WSI 导出多为 INVALID）；实测后再扩 |
| fences | info `version = 2`，不提供 syncobj（核心据此不通告 timeline syncobj）；DRI3 1.2 fence 走 xshmfence（容器内 libxshmfence 用 memfd 可用） |

呈现路径：Xwayland 的窗口呈现最终要为 window pixmap 取得 wl_buffer
（`xwayland-present.c` 与 `xwl_window` 的 flip 逻辑）。直通 pixmap 的
wl_buffer 用 `zwp_linux_buffer_params_v1` 从其 dma-buf 直接 `create_immed`；
`xwayland-dmabuf.c` 已有与合成器 linux-dmabuf 接口打交道的代码可复用。
wl_buffer 的 release 事件驱动 PresentIdleNotify，让客户端回收缓冲。

服务器侧绘制回退：fb/shadow 需要读画 pixmap 时 mmap 该 dma-buf
（Mali 导出的 WSI dma-buf 支持 CPU 映射；Lorie 的 RAW_MMAPPABLE_FD 是
同一思路）。若个别分配不可映射，则拒绝服务器绘制、只许客户端自绘
（GL/Vulkan 客户端本就全量自绘，影响面小）。

## 4. 与 Anland 的关系

补丁版 Xwayland 替换 xwayland-satellite 现在拉起的原版二进制即可，
satellite/niri 的集成方式不变；Anland 的 daemon、consumer、producer
零改动。两段 dma-buf 交接（客户端→niri、niri→手机）都已在原生 Wayland
路径上真机验证过，本方案唯一的新增量是中间这层 X 服务器。

## 5. 里程碑

- **M0 骨架 ✅（2026-12-06）**：新后端可编译、可被选中启动；Xwayland 在
  shm 模式下行为与现状一致；DRI3 扩展已通告。实现：`src/` 下的后端源文件
  + `patches/0001`（5 文件 +26 行的集成补丁），上游 pin 在
  `8e980b3d`。本地验证（headless weston + `tests/dri3-probe.c`）：
  DRI3 版本 1.2、DRI3Open 回 fd、PixmapFromBuffer 成功、
  BufferFromPixmap 往返 nfd=1/stride 正确，PROBE PASS；不带
  `XWL_DMABUF_PASSTHROUGH` 时 DRI3 查询直接失败（后端完全惰性、
  原版无此能力），负对照成立。
- **M1 直通打通 ✅（2026-12-06，服务器侧）**：pixmap_from_fds +
  wl_buffer 呈现 + Present 完成/空闲通知闭环；用 fork Mesa 的 EGL-on-X11 小程序或
  glmark2-es2 的 X11 版验证出画，且 renderer 字符串为 PanVK（GPU 渲染）。
  实现：后端自绑合成器的 linux-dmabuf 全局（上游的绑定在 glamor-only 的
  feedback 代码里），`xwl_pixmap_get_wl_buffer` 分发最先问直通后端，
  buffer 的 release 事件接回 pixmap 的 release-callback 注册表驱动
  IdleNotify。本地验证（headless weston 双渲染器 + 探针）：pixman/GL 两
  模式下 Present 5/5 complete+idle；flip 模式（探针用 Composite 重定向
  窗口模拟合成式 WM）下 WAYLAND_DEBUG 实见服务器发出
  zwp_linux_buffer_params 的 add/create_immed，flip 门槛通过。
  本地天花板：探针的"dma-buf"是 memfd，weston 无法真正导入，故 flip 的
  帧回调闭环只能在真机（niri + 真实 Mali dma-buf）上完成——归 M2。
  过程中修掉两个真 bug：priv 结构改 calloc（buffer 字段未初始化曾致
  销毁时崩溃）、params failed 处理只标记不销毁已交出的 wl_buffer
  （use-after-free）。另注：无 WM 的裸 weston 下窗口不重定向、
  GetWindowPixmap 返回根 pixmap（640x480），任何 Xwayland 都不可能
  flip——探针的 flip 模式因此显式做 Composite 重定向。
- **M2 真机应用 ✅（2026-12-06）**：目标机（天玑 9400+、Debian 13
  容器、satellite + niri + Anland）实测：glmark2-es2 持续动画、
  vkcube 旋转、Godot 4.3 以 X11 后端 + Vulkan 启动（编辑器完整
  出画，不再报 present queue 错误）。真机排障沉淀的四个关键点：
  ①fork 的 raw 模式用私有 modifier 1274（0x4fa）标记可直接 mmap
  的 fd，后端须接受并在给合成器时译回 LINEAR；②linux-dmabuf 须
  绑 v2，create_immed 是 v2 方法，v1 绑定会被 smithay 系合成器
  断连（weston 不校验，本地测不出）；③DRI3Open 必须回 BadMatch
  （XWL_KBASE_NO_OPEN）——回真 fd 会把 fork 的 EGL dri2 探测带偏
  而离屏渲染（Lorie 无 open 钩子正是此理）；④呈现须走拷贝路径
  （XWL_KBASE_NO_FLIP）：satellite 对零拷贝转发的 dmabuf 缓冲从
  不释放、帧回调仅约 0.3 Hz，flip 一轮即饿死；pixmap 带 CPU
  映射（fbCreatePixmap + mmap + ModifyPixmapHeader）后 Present
  拷贝路径循环通畅。GLX 经 -Dglx=true 的 DRISWRast 提供方开启
  （构建需 dri.pc），真机客户端实际走 zink 直通上下文。Blender
  (GL) 止步于 PanVK 顶点级 SSBO=0 的能力检查（Mali 分块架构的
  vertexPipelineStoresAndAtomics 限制），与显示链无关。
- **M3 打磨 ✅（2026-12-06，本地验证）**：①private key 在 env 检查
  之前无条件注册——后端关闭时 xwayland-pixmap.c 的分发仍会调用
  后端查询，未注册的 key 在断言构建下 abort（本地实锤），负对照
  （无 env 启动 + DRI3 缺席）已通过；②DRI3Open 定版为默认
  BadMatch（XWL_KBASE_OPEN_DEVICE=1 才发 fd），与 Lorie 对齐；
  ③移除 slack 保护页——真机上地址恒被相邻 fb 分配占据、从未生效，
  属死代码；④M1 时代本地出现过一次的 rootless flip 崩溃
  （xwl_present_pixmap → RegionUninit）在当前代码连跑 15 次 flip
  探针未复现（其间已修 calloc/引用计数等同类问题），关闭观察。
  fence 语义（raw 模式无服务器侧 fence、靠 PresentIdleNotify 门控
  图像复用）与 resize 维持现状，真机已证稳定。

## 6. 风险与未知

- PanVK kbase WSI 实际导出的 dma-buf 的 format/modifier 集合需实测，
  决定 `get_modifiers` 的通告值（M1 前先在真机抓一份）。
- 隐式同步：无 DRM syncobj 时依赖 dma-buf 的 dma-resv 隐式同步；
  Mali dma-buf 与 niri 导入端都走 dma-resv，预期可行，花屏/撕裂即
  否证信号（M1 重点观察）。
- CPU 映射：个别 Mali 分配可能不带 CPU 访问标志，见 §3 的回退策略。
- 上游漂移：xserver 的 DRI3 syncobj passthrough 是近期新代码，
  `xwl_dri3_info` 结构在动；后端尽量贴着它的形状写，控制 rebase 成本。
- 合成器侧：niri 经 satellite 接收 wl_buffer 时对 linux-dmabuf 的
  要求（feedback 版本）已有原生路径的成功先例，但 X 窗口经 satellite
  多一层转发，需在 M1 实测确认。

## 7. 参考源码

- 上游 xserver（gitlab.freedesktop.org/xorg/xserver）master @ 2026-12-06：
  `dri3/dri3.h`、`dri3/dri3_screen.c`、`hw/xwayland/xwayland-glamor-gbm.c`
  （`xwl_dri3_open_client`、`glamor_pixmap_from_fds`、`xwl_dri3_info`）、
  `hw/xwayland/xwayland-dmabuf.c`、`hw/xwayland/xwayland-present.c`
- termux/termux-x11：`lorie/src/main/cpp/lorie/xserver/InitOutput.c`
  （`lorieDri3Info`、`loriePixmapFromFds`）、`lorie/src/main/cpp/lorie/buffer.c`、
  `lorie/src/main/cpp/patches/xserver.patch`
- Alhkxsj/mesa @ `94381072`：`PANVK_KBASE_DRI3=raw` 的客户端行为
  （dri3 loader 与 PanVK X11 WSI）
