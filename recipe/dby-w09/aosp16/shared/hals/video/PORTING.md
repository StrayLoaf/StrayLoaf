# vendor/v4l2_codec2 移植说明

本目录是 AOSP `external/v4l2_codec2` 的设备化复刻，供 `dby-w09` 上各 Android 16 system 的
`media` 单元把 SM8250 的 Venus V4L2 M2M 节点接进 Codec2。`README.md` 是上游原文，
保持原样；设备化的取舍记在本文件。

三条移植补丁的清单与落点见 [`../README.md`](../README.md) 的表格，本文件只写每条补丁
要解决的问题与实现方式，两份不重复同一份内容。

## 来源与模块改名

- 上游：`external/v4l2_codec2`，`android-16.0.0_r4`（提交 `64b2515`，2025-07-09）。
- 复制范围：`common/`、`components/`、`plugin_store/`、`service/`、`v4l2/` 与
  `METADATA`、`NOTICE`、`MODULE_LICENSE_BSD`、`OWNERS`。`tests/`、`PREUPLOAD.cfg` 与
  `.clang-format` 不随行，阶段目录里不需要它们。
- 模块名统一加 `dby_` 前缀，避免与 AOSP 树内同名模块冲突；五个模块的声明分在
  `common/`、`components/`、`plugin_store/`、`service/`、`v4l2/` 各自的 `Android.bp`。
- 组件名沿用上游的 `c2.v4l2.*`，框架与播放器按这个名字选组件，改名会让
  `/vendor/etc/media_codecs_c2.xml` 与 `codec2-probe` 的输出对不上。
- `service/dby-codec2.rc`、`service/seccomp_policy/dby-codec2.policy`、
  `service/android.hardware.media.c2@1.2-service-v4l2.xml` 是本项目新增的配套文件；
  上游只提供 `.rc` 与 VINTF 片段的模板，rc 里的服务名与 seccomp 路径按本机改写。

## 三条移植补丁

### HEVC 的 CSD 并进第一帧

上游把 CSD 当成独立的工作项送进设备。本机固件收到只带 VPS/SPS/PPS、又没有
`CODECCONFIG` 标志的缓冲时报 `H265_CONFIG_FLAG_MISSING`，按默认 SPS 编造一张图并等
CAPTURE 缓冲；宿主此时还在等 `SOURCE_CHANGE` 才建输出队列，两侧互相等待。venus 驱动
不转发 `CODECCONFIG` 标志，无法用标志区分参数集与普通帧。`DecodeComponent::processCSDWork()`
因此把 HEVC 的 CSD 先存进 `mPendingCSD`，`processWork()` 在送第一帧时用
`mergePendingCSD()` 拼成一段连续缓冲再下送。合并缓冲按 CSD 加帧的实际长度与
`getInputBufferSize()` 的较大值分配，vb2 的 `sizeimage` 检查不会拒绝。映射失败或拿不到
线性块池时退回单独送 CSD，并打一条警告。H.264 固件不产生这张伪造帧，保持上游送法。

### GRALLOC 输出块的编号

`VideoFramePool` 要给每块输出缓冲算一个编号，用它在回收时判断是否超过上限。上游的
GRALLOC 分支从 `_C2BlockFactory::GetGraphicBlockPoolData()` 取 `BufferPoolData` 的
`mId`，而本机的 `BASIC_GRAPHIC` 块没有 pool data，AIDL bufferpool2 的块又不是
`TYPE_BUFFERPOOL`，两条路都取不到。`getBufferIdFromGraphicBlock()` 把 GRALLOC 与
`SECURE_GRAPHIC` 一并并到 `BUFFERQUEUE` 分支，按 dmabuf inode 取编号。编号在块被回收
之后仍然稳定，安全解码的块走同一条路。

### 分辨率变化后回写画面尺寸

同步模式的客户端按输出格式里的 `C2StreamPictureSizeInfo::output` 分配用于复制帧的缓冲。
组件不更新这个参数时，分辨率变大后的复制一直按起始尺寸进行，报 insufficient capacity。
`DecodeComponent::onOutputFrameReady()` 在每帧出队时问
`DecodeInterface::updatePictureSize()` 当前画面尺寸，与已配置的值不同就把新的
`C2StreamPictureSizeInfo::output` 放进该帧的 `output.configUpdate`。值相同时返回空指针，
不产生多余更新。

## 组件名与 media_codecs_c2.xml

服务注册的 store 枚举 `c2.v4l2.{avc,hevc,vp8,vp9}.{decoder,encoder}` 与对应的 secure
变体；暴露给框架的只有 AVC 与 HEVC 两路解码器，清单在本目录之外的
`shared/vendor/media_codecs_c2.xml`，装到 `/vendor/etc/media_codecs_c2.xml`。框架按
`/product/etc`、`/odm/etc`、`/vendor/etc` 的顺序查找这个文件名。VP9 与 VP8 的组件能建
实例，固件在 EOS 之后的收尾命令上断言，修好排空路径之前不写进清单，播放器因此退回 `c2.android.*`。

## HIDL 1.2 store 与兼容矩阵

服务用 HIDL 注册 `android.hardware.media.c2@1.2::IComponentStore/default`，VINTF 片段是
`shared/vendor/vintf/android.hardware.media.c2.xml`。这条声明落在框架兼容矩阵之外：

- 日期命名的框架矩阵（202404、202504、202604）只列 AIDL 形态的
  `android.hardware.media.c2`，HIDL 条目只保留在旧的数字级别矩阵（level 6、7、8）里
  （`hardware/interfaces/compatibility_matrices/`）。
- 本设备的 vendor 清单不写 target-level，libvintf 按最老设备处理，矩阵外的条目只记录
  差异，引导期的兼容性检查因此仍然通过。清单侧的说明见
  `shared/vendor/vendor-manifest.xml`。
- 框架的 `IsCodec2AidlHalSelected()` 读 `media.c2.hal.selection`，缺省值为 `hidl`；
  Android 17 的参考实现 `external/v4l2_codec2` 仍只提供 HIDL 的 store。

现状：Android 16 与 Android 17 两个代次都把 HIDL 路径当作默认，组件工作正常。框架侧
把默认值改成 `aidl` 之后，这里要新写一个 AIDL 的 `IComponentStore` 才能继续用 Venus。

## 阶段目录必须在 vendor 下

配方 `media` 单元的 `stage` 是 `vendor/strayloaf/dby-w09/hals/video`。`libchrome` 的
`visibility` 只列出 `//vendor:__subpackages__`、`//external/v4l2_codec2:__subpackages__`
与少数几个目录，`device/` 下的阶段目录链接不到它，soong 在依赖检查阶段即报错。

## 构建与产物

五个 `dby_` 模块的产物与依赖闭包补齐的三十四个库都在配方 `dby-w09/aosp16` 的
`media` 单元里声明，闭包清单同时记在 `shared/lists/vendor-hal.list` 的
`media-root` 段。

更新时间：2026-12-13 09:11 +08:00
