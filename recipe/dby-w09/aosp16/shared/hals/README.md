# HAL 的来源与许可证

更新时间：2026-12-05 22:42 +08:00

本目录收各 HAL 的实现与配置，分两类来源：

| 目录 | 来源 | 许可证 |
|:--|:--|:--|
| `audio/` | AOSP `hardware/interfaces/audio/aidl/default`，`android-16.0.0_r4` | 上游 `Apache-2.0`，见各文件头 |
| `video/` | AOSP Codec2 的 `v4l2_codec2` | 上游 BSD 式许可证，见该目录 `NOTICE` |
| `lights/`、`vibrator/`、`wifi/`、`displayquality-se/`、`health-seh/`、`ssc/hal` 与 `ssc/src` | 本项目编写 | `GPL-3.0-or-later` |
| `qtee/` | 本项目编写，与内核一起编译的驱动 | `GPL-2.0-only` |
| `ssc/third_party/protobuf-c` | protobuf-c | `BSD-2-Clause`，全文在该目录 `LICENSE` |

`audio/` 与 `video/` 的文件头保留上游许可证，本项目新增与修改的部分按
`GPL-3.0-or-later` 贡献。两种许可证可以合并，整棵 HAL 因此按 `GPL-3.0-or-later`
一并分发。

`ssc/` 的信封与传感器报文结构派生自 libssc（`GPL-3.0-or-later`），`proto/` 下有说明。

## 移植自 gaokun3-dev 的三条补丁

`video/components/` 里有三条补丁移植自 [gaokun3-dev/gaokun-android](https://github.com/gaokun3-dev/gaokun-android)
（项目许可证 `GPL-3.0-or-later`，其中内核补丁为 `GPL-2.0-only`）：

| 上游补丁 | 落点 |
|:--|:--|
| `v4l2-codec2/0005` HEVC 的 CSD 并进第一帧 | `components/DecodeComponent.cpp` 的 `processCSDWork()` 与 `mergePendingCSD()` |
| `v4l2-codec2/0006` GRALLOC 输出块按 dmabuf inode 取编号 | `components/VideoFramePool.cpp` 的 `getBufferIdFromGraphicBlock()` |
| `v4l2-codec2/0015` 分辨率变化后回写画面尺寸 | `components/DecodeInterface.cpp` 的 `updatePictureSize()` |

`v4l2-codec2/0001`、`0002` 的做法在本仓库另行实现（`V4L2Queue::setFormat()` 沿用
驱动当前格式、`getFormat()` 退回 `S_FMT` 的结果）。
