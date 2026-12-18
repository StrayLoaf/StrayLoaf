# 致谢与第三方组件

更新时间：2026-12-18 18:38 +08:00

下表列出本仓库收有的第三方成果。本项目原创的代码、脚本、文档与配方采用
`GPL-3.0-or-later`，全文见根目录 `LICENSE`；各组件沿用原有许可证，仓库内随组件保存的
许可证与声明文件列在表中，其余组件的许可证全文见各自上游项目。

| 组件 | 位置 | 许可证 | 出处 |
|:--|:--|:--|:--|
| protobuf-c | `recipe/dby-w09/aosp16/shared/hals/ssc/third_party/protobuf-c` | `BSD-2-Clause`，全文在该目录 `LICENSE` | protobuf-c |
| libssc 的协议与报文结构 | `recipe/dby-w09/aosp16/shared/hals/ssc` 的 `proto/` 与 `src/` | `GPL-3.0-or-later` | libssc |
| AOSP 音频 HAL 默认实现 | `recipe/dby-w09/aosp16/shared/hals/audio` | `Apache-2.0`，见各文件头 | AOSP `hardware/interfaces/audio/aidl/default`，`android-16.0.0_r4` |
| AOSP 视频 HAL | `recipe/dby-w09/aosp16/shared/hals/video` | 上游 BSD 式许可证，见该目录 `NOTICE` 与 `MODULE_LICENSE_BSD` | AOSP `external/v4l2_codec2`，`android-16.0.0_r4` |
| libcamera 0.8.0 | `recipe/dby-w09/aosp16/shared/hals/camera/libcamera` | `LGPL-2.1-or-later` 等，各文件按文件头 SPDX 声明，见 `COPYING.rst` 与 `LICENSES/` | libcamera `v0.8.0`（提交 `df8e348`） |
| 时区边界数据 | `recipe/dby-w09/aosp16/shared/apps/timezone/assets/tzdata.bin` | `ODbL-1.0`，见该目录 `NOTICE` | timezone-boundary-builder 2025b |
| gaokun3-dev 的 Codec2 补丁 | `recipe/dby-w09/aosp16/shared/hals/video/components`，移植 `0005`、`0006`、`0015` 三条 | `GPL-3.0-or-later`，其中内核补丁为 `GPL-2.0-only` | `gaokun3-dev/gaokun-android` |
| FFmpeg 7.1（`libavcodec`、`libavformat`、`libswscale`、`libswresample`、`libavutil`） | `tools/video-probe`，构建期从 `.tmp/ffmpeg/src` 获取源码编静态库 | `LGPL-2.1-or-later` | FFmpeg `release/7.1` |
| 内核补丁与设备树 | `recipe/dby-w09/aosp16/shared/patches`、`recipe/dby-w09/aosp16/shared/dts`、`recipe/dby-w09/archlinux/patches` | `GPL-2.0-only` | Linux 内核、qualcomm-linux |
| U-Boot 补丁 | `recipe/dby-w09/aosp16/shared/patches/external/uboot` | `GPL-2.0-or-later` | U-Boot |
| drm_hwcomposer 补丁 | `recipe/dby-w09/aosp16/shared/patches/external/drm_hwcomposer` | 沿用上游 drm_hwcomposer 许可证 | AOSP `drm_hwcomposer` |
| hexagonrpcd 补丁 | `recipe/dby-w09/aosp16/shared/patches/external/hexagonrpc`、`tools/upstream/hexagonrpc` | 沿用上游 hexagonrpcd 许可证 | `linux-msm/hexagonrpc`、`aaronsb/sm-x800-linux` 的 pmaports 叠加层 |
| EDK2 与 EfiFs 补丁 | `recipe/dby-w09/edk2/patches`、`recipe/dby-w09/edk2/efifs-patches` | 沿用 EDK2 许可证，部分文件为 `BSD-2-Clause-Patent`；EfiFs 为 `GPL-3.0` | EDK2、EfiFs |
| Skyward 补丁 | `recipe/dby-w09/skyward/patches` | `AGPL-3.0-or-later` | `kirklin/skyward` |
| BlueZ HOGP 补丁 | `tools/upstream/bluez` | 沿用上游 BlueZ 许可证 | BlueZ 5.87 |
| libssc 的 CCT 补丁 | `tools/upstream/libssc` | `GPL-3.0-or-later` | libssc |
| power-profiles-daemon 的 qcom 驱动 | `tools/upstream/power-profiles-daemon` | `GPL-3.0-or-later` | power-profiles-daemon |

各 HAL 的组合许可证与移植补丁的位置见
`recipe/dby-w09/aosp16/shared/hals/README.md`。

感谢 GitHub 用户 [@LCX555666](https://github.com/LCX555666) 在 Type-C 全功能支持与 PD 充电修复上的贡献。
