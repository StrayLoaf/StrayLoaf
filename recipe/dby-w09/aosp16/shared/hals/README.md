# DBY-W09 的 vendor HAL 单元

更新时间：2026-12-17 18:20 +08:00

本目录是 `dby-w09` 上所有 Android 16 system 共用的自编 HAL 兼容层。这里的实现由硬件决定，
更换 system 时保持固定。每个单元的实现、接口版本与已知限制写在该单元自己的 README 里；
本文件说明来源与许可证、单元清单、目录约定、接口版本与框架兼容矩阵的对照，以及移植补丁
的落点。

## 来源与许可证

| 目录 | 来源 | 许可证 |
|:--|:--|:--|
| `audio/` | AOSP `hardware/interfaces/audio/aidl/default`，`android-16.0.0_r4` | `Apache-2.0`，见各文件头 |
| `video/` | AOSP `external/v4l2_codec2`，`android-16.0.0_r4`（提交 `64b2515`） | 上游 BSD 式许可证，见该目录 `NOTICE` 与 `MODULE_LICENSE_BSD` |
| `camera/libcamera/` | 上游 libcamera `v0.8.0`（提交 `df8e348`）与两处设备补丁 | `LGPL-2.1-or-later`，各文件与 IPA 按文件头 SPDX 声明，见 `COPYING.rst` 与 `LICENSES/` |
| `camera/provider/` | 本项目编写 | `GPL-3.0-or-later` |
| `lights/`、`vibrator/`、`usb/`、`health/`、`gnss/`、`ssc/hal` 与 `ssc/src`、`wifi/` | 本项目编写 | `GPL-3.0-or-later` |
| `qtee/` | 本项目编写，静态链接的 TEE 客户端库与探针 | `GPL-2.0-only` |
| `ssc/third_party/protobuf-c` | protobuf-c | `BSD-2-Clause`，全文在该目录 `LICENSE` |

许可证按目录与文件分别声明，引用某个单元时以该目录的文件头为准。`audio/`、`video/`
与 `camera/libcamera/` 保留上游许可证；camera 构建时从 AOSP `external/` 取用的 libyaml、
libyuv、libexif、libjpeg-turbo 与 libhardware 同样按各自上游许可证使用，源码不入库；`audio/` 下本项目新增的 `alsa/SmartPa.cpp`、`SmartPa.h`、`Route.cpp` 与
`Route.h` 同样采用 `Apache-2.0`，文件头标注 2026 The AoLoA Project。`qtee/` 的源码统一
标注 `GPL-2.0-only`。`ssc/proto/` 的信封与传感器报文定义派生自 libssc
（`GPL-3.0-or-later`），文件头保留原版权与许可证。

## 单元一览

| 单元 | 内容 |
|:--|:--|
| [`lights/`](lights/README.md) | 多色通知灯，三盏逻辑灯合成一路 sysfs 写入 |
| [`vibrator/`](vibrator/README.md) | ERM 转子马达，经 evdev 的力反馈接口通断 |
| [`usb/`](usb/README.md) | 端口 HAL 与 gadget HAL，两个独立进程 |
| [`health/`](health/README.md) | 健康 HAL 与存储支，按 uevent 读取电池状态，UFS 手动回收 |
| [`gnss/`](gnss/README.md) | AG3335 的 GNSS HAL，直接控制电源与串口，`$PAIR` 初始化与 NMEA 解析 |
| [`ssc/`](ssc/README.md) | SSC 客户端与 sensors HAL，含 protobuf-c 运行时 |
| [`audio/`](audio/README.md) | core 与 effect 两个可执行文件，ALSA 后端与 TFA9874 功放 |
| [`video/`](video/PORTING.md) | Venus 的 Codec2 组件，设备化说明在这里；目录里的 `README.md` 是上游原文 |
| [`camera/`](camera/README.md) | libcamera 0.8.0 simple pipeline 与 softisp 软件 ISP，外加 AIDL CameraProvider V1 服务；当前完成 M0 注册与双摄枚举 |
| [`qtee/`](qtee/README.md) | `/dev/qseecom` 客户端库与原始请求探针 |
| [`wifi/`](wifi/README.md) | legacy `wifi_hal` 函数表，源码已收进仓库，尚未接进构建 |

## 目录约定

每个单元占一个子目录，内部的排布固定：

| 项 | 位置 |
|:--|:--|
| 构建声明 | 单元根的 `Android.bp`；`camera/` 使用 `build.sh` 经配方 `build.script` 独立交叉编译；`video/` 的五个模块分在 `common/`、`components/`、`plugin_store/`、`service/`、`v4l2/` 各自的 `Android.bp` |
| 注册入口 | 单元根的 `main.cpp`；`usb/` 另有 `gadget_main.cpp`，`audio/` 另有 `EffectMain.cpp`，`video/` 是 `service/service.cpp` |
| 说明 | 单元根的 `README.md`；`video/` 的 `README.md` 保持上游原文，设备化内容写在 `PORTING.md` |
| 接口版本 | VINTF 片段 `../vendor/vintf/<HAL 名>.xml` 的 `<version>`，与 `Android.bp` 链接的 `<HAL 名>-V<N>-ndk` 库用同一个版本号；`video/` 的声明是 HIDL 形态，写在 `../vendor/vintf/android.hardware.media.c2.xml` |
| rc | `../vendor/` 下按单元一份，例如 `lights.rc`、`vibrator.rc`、`audio.rc` 与 `audio-effect.rc`、`sensors.rc`、`usb-port.rc` 与 `usb-gadget-hal.rc`、`health.rc` 与 `health-storage.rc`；`video/` 的在单元内的 `service/dby-codec2.rc` |
| SELinux | `../selinux/vendor_sepolicy.cil` 声明域与 exec 类型，`vendor_file_contexts` 登记可执行文件路径；服务名标签沿用平台的 `plat_service_contexts`，`vendor_service_contexts` 只登记额外的 passthrough 项（当前为 `mapper/minigbm`） |
| 清单 | `../lists/` 下的对应清单（多数单元在 `vendor-hal.list`，health 单独一份 `health.list`）：镜像内路径、标签与产物根名 |
| 产物根 | 配方的 `vendor.roots` 里一个 `@artifacts/<角色>`，清单第三列按名字引用 |

树内暂存目录按单元分开：`build.soong.stage` 写作 `device/strayloaf/dby-w09/hals/<单元>`，
`video/` 因 `libchrome` 的 visibility 只对 `//vendor` 开放，写作
`vendor/strayloaf/dby-w09/hals/video`。

`wifi/` 只有源码，未提供 `Android.bp`，配方里也没有对应的 `build.soong` 单元；`qtee/` 的
`Makefile` 默认从仓库根推导 `ingredient/kernel/android17-6.18` 与 `.tmp/qtee-build`，原料树
本身缺少补丁后的 UAPI 头，编译时需把 `SRC` 指向完成 `prepare` 的源码树。当前配方未声明
该目录的编译单元，`qtee/` 作为源码与参考构建入口保留。

## 接口版本与框架兼容矩阵

下表列出各单元声明的接口版本，与两份日期命名的框架兼容矩阵（FCM，位于
`/mnt/aosp/hardware/interfaces/compatibility_matrices/`）给出的版本范围：

| 单元 | 声明 | Android 16（FCM 202504） | Android 17（FCM 202604） |
|:--|:--|:--|:--|
| `lights/` | `android.hardware.light` V2，`ILights/default` | 2 | 2 |
| `vibrator/` | `android.hardware.vibrator` V3，`IVibrator/default` 与 `IVibratorManager/default` | 1 至 3 | 1 至 4 |
| `usb/` | `android.hardware.usb` V3，`IUsb/default` | 1 至 3 | 1 至 3 |
| `usb/` | `android.hardware.usb.gadget` V1，`IUsbGadget/default` | 条目未声明版本 | 条目未声明版本 |
| `health/` | `android.hardware.health` V4，`IHealth/default` | 3 至 4 | 3 至 4 |
| `health/` | `android.hardware.health.storage` V1，`IStorage/default` | 1 | 1 |
| `gnss/` | `android.hardware.gnss` V6，`IGnss/default` | 2 至 6 | 2 至 7 |
| `ssc/` | `android.hardware.sensors` V3，`ISensors/default` | 2 至 3 | 2 至 3 |
| `camera/` | `android.hardware.camera.provider` V1，`ICameraProvider/internal/0` | 1 至 3 | 1 至 3 |
| `audio/` | `android.hardware.audio.core` V3，`IModule/default` 与 `IConfig/default` | 1 至 3 | 1 至 4 |
| `audio/` | `android.hardware.audio.effect` V3，`IFactory/default` | 1 至 3 | 1 至 3 |
| `video/` | `android.hardware.media.c2` HIDL 1.2，`IComponentStore/default` | 只列 AIDL 形态的 V1 | 只列 AIDL 形态的 V1 |
| `qtee/` | 无 HAL 接口 | 无 | 无 |
| `wifi/` | legacy `wifi_hal` 函数表，无 VINTF 声明 | 无 | 无 |

`android.hardware.light` 在两份矩阵里都是固定版本 2。`usb.gadget` 的矩阵条目未声明
`<version>`，任意版本的实例都接受。

`health/` 的两条声明里，`IHealth` 用 V4：V4 相对 V3 只多了 `hingeInfos` 与
`getHingeInfo()`，本机为平板形态，按 V4 声明与矩阵上限一致；`IStorage` 只有 V1。

`vibrator/` 采用 V3：V4 相对 V3 只给回调参数加了 `@nullable` 标注，方法集与事务号相同，
Android 16 的矩阵只声明到 3，V3 同时落在两个代次的范围内。各入口的行为见
[`vibrator/README.md`](vibrator/README.md)。

`audio/` 采用 V3：GSI（Android 16，`CP11.251209.009.A1`）的 audioserver 链接的是
`android.hardware.audio.core-V3-ndk.so`，V4 新增的 `createMmapBuffer` 在 GSI 侧缺失，链接
V4 时 HAL 无法启动。两族的类型与主版本要一致，两份可执行文件一起编译、一起安装，见
[`audio/README.md`](audio/README.md)。

`media.c2` 用 HIDL 1.2 是已知的矩阵外偏差，有三处：

- 日期命名的矩阵（202404、202504、202604）只列 AIDL 形态的
  `android.hardware.media.c2`（V1），HIDL 条目只保留在旧的数字级别矩阵（level 6、7、8）里。
- 本设备的 vendor 清单省略 target-level（`../vendor/vendor-manifest.xml`），libvintf 按
  最老设备处理，矩阵外的条目只记录差异，引导期的兼容性检查因此仍然通过。
- 框架的 `IsCodec2AidlHalSelected()` 读取 `media.c2.hal.selection`，缺省值为 `hidl`；
  Android 17 的参考实现 `external/v4l2_codec2` 仍只提供 HIDL 1.2 的 store。

偏差的完整说明见本节；[`../vendor/vintf/android.hardware.media.c2.xml`](../vendor/vintf/android.hardware.media.c2.xml)
的文件头记录同一结论。

## 移植自 gaokun3-dev 的三条补丁

`video/components/` 里有三条补丁移植自 [gaokun3-dev/gaokun-android](https://github.com/gaokun3-dev/gaokun-android)
（项目许可证 `GPL-3.0-or-later`，其中内核补丁为 `GPL-2.0-only`）。每条要解决的问题与
实现方式见 [`video/PORTING.md`](video/PORTING.md)，这里只列落点：

| 上游补丁 | 落点 |
|:--|:--|
| `v4l2-codec2/0005` HEVC 的 CSD 并进第一帧 | `video/components/DecodeComponent.cpp` 的 `processCSDWork()` 与 `mergePendingCSD()` |
| `v4l2-codec2/0006` GRALLOC 输出块按 dmabuf inode 编号 | `video/components/VideoFramePool.cpp` 的 `getBufferIdFromGraphicBlock()` |
| `v4l2-codec2/0015` 分辨率变化后回写画面尺寸 | `video/components/DecodeInterface.cpp` 的 `updatePictureSize()` |

`v4l2-codec2/0001`、`0002` 的做法在本仓库另行实现（`V4L2Queue::setFormat()` 沿用驱动当前
格式、`getFormat()` 退回 `S_FMT` 的结果）。
