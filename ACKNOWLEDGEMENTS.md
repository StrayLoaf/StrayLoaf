# 致谢与第三方组件

更新时间：2026-12-05 22:43 +08:00

本仓库分发的第三方成果列在下表。本项目原创的代码、脚本、文档与配方采用
`GPL-3.0-or-later`（全文见根目录 `LICENSE`），各组件沿用其原有许可证，全文随组件
所在目录一并保存。

| 组件 | 位置 | 许可证 | 出处 |
|:--|:--|:--|:--|
| protobuf-c | `recipe/dby-w09/aosp16/shared/hals/ssc/third_party/protobuf-c` | `BSD-2-Clause`，全文在该目录 `LICENSE` | protobuf-c |
| libssc 的协议与报文结构 | `recipe/dby-w09/aosp16/shared/hals/ssc` 的 `proto/` 与 `src/` | `GPL-3.0-or-later` | libssc |
| AOSP 音频 HAL 默认实现 | `recipe/dby-w09/aosp16/shared/hals/audio` | `Apache-2.0` | AOSP `hardware/interfaces/audio/aidl/default`，`android-16.0.0_r4` |
| AOSP 视频 HAL | `recipe/dby-w09/aosp16/shared/hals/video` | BSD 式许可证，全文见该目录 `NOTICE` | AOSP Codec2 的 `v4l2_codec2` |
| gaokun3-dev 的 Codec2 补丁 | `recipe/dby-w09/aosp16/shared/hals/video/components`，移植 `0005`、`0006`、`0015` 三条 | `GPL-3.0-or-later`，其中内核补丁为 `GPL-2.0-only` | `gaokun3-dev/gaokun-android` |
| FFmpeg 7.1（`libavcodec`、`libavformat`、`libswscale`） | `tools/video-probe`，构建期在 `.tmp/ffmpeg/src` 取源码编静态库 | `LGPL-2.1-or-later` | FFmpeg `release/7.1` |
| 内核补丁与设备树 | `recipe/*/shared/patches`、`recipe/*/shared/dts` | `GPL-2.0-only` | Linux 内核、qualcomm-linux |
| U-Boot 补丁 | `recipe/*/shared/patches` | `GPL-2.0-or-later` | U-Boot |
| power-profiles-daemon 的 qcom 驱动 | `tools/upstream/power-profiles-daemon` | `GPL-3.0-or-later` | power-profiles-daemon |

各 HAL 的组合许可证与移植补丁的位置见
`recipe/dby-w09/aosp16/shared/hals/README.md`。
