# vendor/v4l2_codec2 移植说明

更新时间：2026-12-17 08:37 +08:00

本目录是 AOSP `external/v4l2_codec2` 的设备化复刻，供 `dby-w09` 上各 Android 16 system 的
`media` 单元把 SM8250 的 Venus V4L2 M2M 节点接进 Codec2。`README.md` 是上游原文，保持
原样；设备化的取舍记在本文件。

三条移植补丁的清单与落点见 [`../README.md`](../README.md) 的表格，本文件写每条补丁要解决
的问题与实现方式。

## 来源与模块改名

- 上游：`external/v4l2_codec2`，`android-16.0.0_r4`（提交 `64b2515`，2025-07-09）。
- 复制范围：`common/`、`components/`、`plugin_store/`、`service/`、`v4l2/` 与 `METADATA`、
  `NOTICE`、`MODULE_LICENSE_BSD`、`OWNERS`。`tests/`、`PREUPLOAD.cfg` 与 `.clang-format`
  未随源码复制，阶段目录无需它们。
- 模块名加 `dby` 标记，避免与 AOSP 树内的同名模块冲突。服务为
  `dby.hardware.media.c2-service`，四个库为 `libdby_c2plugin_store`、
  `libdby_v4l2_codec2_common`、`libdby_v4l2_codec2_components`、
  `libdby_v4l2_codec2_v4l2`，声明分在 `common/`、`components/`、`plugin_store/`、
  `service/`、`v4l2/` 各自的 `Android.bp`。
- 组件名沿用上游的 `c2.v4l2.*`：框架与播放器按这个名字选用组件，改名会让
  `/vendor/etc/media_codecs_c2.xml` 与 `codec2-probe` 的输出出现差异。
- 上游只提供 rc 与 VINTF 片段的模板。本机新增的配套文件是
  [`service/dby-codec2.rc`](service/dby-codec2.rc)（服务名 `dby-codec2`）、
  [`service/seccomp_policy/dby-codec2.policy`](service/seccomp_policy/dby-codec2.policy)
  与 [`android.hardware.media.c2.xml`](../../vendor/vintf/android.hardware.media.c2.xml)。
  seccomp 策略的路径写在 [`service/service.cpp`](service/service.cpp) 的
  `kBaseSeccompPolicyPath`，文件缺失时 minijail 直接 `LOG(FATAL)`。

## 三条移植补丁

### HEVC 的 CSD 并进第一帧

上游把 CSD 当成独立的工作项送进设备。本机固件收到只带 VPS/SPS/PPS、又没有
`CODECCONFIG` 标志的缓冲时报 `H265_CONFIG_FLAG_MISSING`，按默认 SPS 编造一张图并等待
CAPTURE 缓冲；宿主此时还在等待 `SOURCE_CHANGE` 才创建输出队列，两侧互相等待。venus 驱动
不转发 `CODECCONFIG` 标志，无法用标志区分参数集与普通帧。`DecodeComponent::processCSDWork()`
因此把 HEVC 的 CSD 先存进 `mPendingCSD`，`processWork()` 在送第一帧时用
`mergePendingCSD()` 拼成一段连续缓冲再下送。合并缓冲按 CSD 加帧的实际长度与
`getInputBufferSize()` 的较大值分配，vb2 的 `sizeimage` 检查因此接受这一长度。映射失败或无法获取
线性块池时退回单独送 CSD 的做法，并输出一条警告。H.264 固件不产生这张伪造帧，沿用上游的
送法。

### 输入缓冲的 dma-buf 缓存同步

`V4L2Decoder::pumpDecodeRequest()` 送入的线性输入块由 DMA-BUF heap 的 `system` 堆分配，CPU 通过
cached 映射写入码流。vb2 只在首次 attach 时调用 `dma_map_sgtable()` 清理缓存，复用同一个 dmabuf
时不再清理，固件会读到上一帧留在内存里的码流，画面因此出现跨帧花块。实现每次在
`queueDMABuf()` 前对输入 fd 执行 `DMA_BUF_IOCTL_SYNC`（`DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE`）；
未实现同步回调的 dma-buf 仍按内核的默认分支返回成功。

### GRALLOC 输出块的编号与 V4L2 槽位复用

`VideoFramePool` 要为每块输出缓冲分配一个编号，用它在回收时判断是否超过上限。ByteBuffer 模式下
CCodec 给组件配置 `BASIC_GRAPHIC`（allocator GRALLOC=17），块没有 `BufferPoolData`；
`_C2BlockFactory::GetGraphicBlockPoolData()` 返回空指针，上游 GRALLOC 分支在这里解引用空指针。
改按 dmabuf inode 取编号之后仍然不能套用固定块数限制：`BASIC_GRAPHIC` 每次
`fetchGraphicBlock()` 都会分配新的 dmabuf，inode 递增且不回环，达到 CAPTURE 片数后
`shouldDropBuffer()` 会把每一块新块丢弃。

实现把 GRALLOC 排除在 `VideoFramePool` 的固定块数限制之外，同时在 `V4L2Decoder` 中把
V4L2 槽位与块的映射改成动态绑定：`serviceDeviceTask()` 在输出 DQBUF 后擦除旧块到槽位的映射，
`onVideoFrameReady()` 为新块取任意空闲 CAPTURE 槽位。`BUFFERQUEUE`、安全块等稳定块池仍保留
块数限制与固定映射；CAPTURE 片数按 `getNumOutputBuffers()` 计算，本板取 25（回退值 32）。

### 分辨率变化后回写画面尺寸

同步模式的客户端按输出格式里的 `C2StreamPictureSizeInfo::output` 分配用于复制帧的缓冲。
组件未更新这个参数时，分辨率变大后的复制一直按起始尺寸进行，报 insufficient capacity。
`DecodeComponent::onOutputFrameReady()` 在每帧出队时查询
`DecodeInterface::updatePictureSize()` 返回的当前画面尺寸，与已配置的值出现差异就把新的
`C2StreamPictureSizeInfo::output` 放进该帧的 `output.configUpdate`。值相同时返回空指针，
不产生多余的配置更新。

### 设备节点编号与权限

`V4L2Device::getDeviceInfosForType()` 原先只扫描 `/dev/video0` 到 `/dev/video9`。节点编号
取决于模块注册顺序：相机 VFE 驱动先加载时，Venus 编码器与解码器落在 `/dev/video14` 与
`/dev/video15`，组件建链报 `Failed to open device for H264`。扫描范围改为 0 到 63；
`shared/vendor/ueventd.rc` 里的 `/dev/video0`、`/dev/video1` 两条固定规则改为
`/dev/video*`，把全部 video 节点交给 media:media，重启后节点编号变化时服务仍有权限。

### 输入队列片数与可见裁剪

`V4L2Decoder::kNumInputBuffers` 取 32，与本板固件要求的输入队列片数、驱动 `0028` 的
`VDEC_MAX_BUFS` 以及 `venus-drain` 的实测配置一致；少于 32 片时固件会零星丢帧或把输入标成
`DATACORRUPT`，播放画面出现大块马赛克。输入块入队前还需显式同步 dma-buf 缓存，见上一节。
可见裁剪由内核补丁
`0042-media-venus-preserve-crop-on-sfmt.patch` 在 `vdec_s_fmt()` 中保留：编码尺寸未变时
不再把固件事件带回的 `inst->crop` 重置成 32 对齐的编码尺寸，组件因此能从
`VIDIOC_G_SELECTION` 取回 720 行可见矩形，底部 16 行零填充不再进入显示。

## 组件名与 media_codecs_c2.xml

服务注册的 store 枚举 11 个组件：编码器 `c2.v4l2.avc.encoder`、`c2.v4l2.vp8.encoder`、
`c2.v4l2.vp9.encoder`；解码器 `c2.v4l2.{avc,vp8,vp9,hevc}.decoder` 与四路 `.secure` 变体，
安全形态只出现在解码一侧。暴露给框架的是 AVC 与 HEVC 两路解码器，清单在
[`../../vendor/media_codecs_c2.xml`](../../vendor/media_codecs_c2.xml)，装到
`/vendor/etc/media_codecs_c2.xml`；框架按 `/product/etc`、`/odm/etc`、`/vendor/etc` 的顺序
查找这个文件名。

VP9 与 VP8 的组件能够创建实例，固件在 EOS 之后的收尾命令上断言，排空路径修复之前未写入
清单，播放器因此退回 `c2.android.*`。

编码器同样未写入清单，编码会话尚未验证：`codec2-probe` 能枚举到三路编码器，
`c2.v4l2.vp9.encoder` 创建时报 `V4L2EncodeInterface: No supported profiles`，
`/dev/video0` 只做过注册检查。

## HIDL 1.2 store 与兼容矩阵

服务用 HIDL 注册 `android.hardware.media.c2@1.2::IComponentStore/default`，这条声明落在
日期命名的框架兼容矩阵之外。偏差的三条要点、保留 HIDL 的理由与引导期兼容性检查仍然通过
的依据，见 [`../README.md`](../README.md) 的「接口版本与框架兼容矩阵」一节。

## 阶段目录位于 vendor 目录下

配方 `media` 单元的 `stage` 是 `vendor/strayloaf/dby-w09/hals/video`。`libchrome` 的
visibility 只对 `//vendor` 与少数 `external` 目录开放，`device/` 下的阶段目录链接不到它，
取舍见 [`../README.md`](../README.md) 的「目录约定」一节。

## 设备侧安装与权限

| 项 | 取值 | 出处 |
|:--|:--|:--|
| 服务二进制 | `/vendor/bin/hw/dby.hardware.media.c2-service` | 配方 `dby-w09/aosp16` 的 `media` 单元 |
| 四个库 | `/vendor/lib64/libdby_*.so` | 同上 |
| rc | `/vendor/etc/init/dby-codec2.rc`；服务名 `dby-codec2`，`class hal`，`user media`，`group mediadrm drmrpc` | [`service/dby-codec2.rc`](service/dby-codec2.rc) |
| VINTF | `/vendor/etc/vintf/manifest/android.hardware.media.c2.xml`，HIDL 1.2 | [`../../vendor/vintf/android.hardware.media.c2.xml`](../../vendor/vintf/android.hardware.media.c2.xml) |
| 组件清单 | `/vendor/etc/media_codecs_c2.xml` | [`../../vendor/media_codecs_c2.xml`](../../vendor/media_codecs_c2.xml) |
| seccomp 策略 | `/vendor/etc/seccomp_policy/dby-codec2.policy` | [`service/service.cpp`](service/service.cpp) 的 `kBaseSeccompPolicyPath` |
| 域与 exec 类型 | `dby_codec2_default`、`dby_codec2_default_exec` | [`../../selinux/vendor_sepolicy.cil`](../../selinux/vendor_sepolicy.cil)、[`../../selinux/vendor_file_contexts`](../../selinux/vendor_file_contexts) |
| 设备节点 | `/dev/video*`，`media:media 0660` | [`../../vendor/ueventd.rc`](../../vendor/ueventd.rc) |

配方 `media` 单元共声明 39 个模块条目：五个本单元模块与依赖闭包补齐的三十四个库。闭包按
产物 NEEDED 与设备 `/vendor/lib64` 的差集生成，GSI 的 `/system/lib64` 对 vendor 命名空间
只开放 LLNDK，其余依赖必须落在 `/vendor/lib64`；清单记在
[`../../lists/vendor-hal.list`](../../lists/vendor-hal.list) 的 `media-root` 段。
