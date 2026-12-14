# vendor/audio-hal

DBY-W09 的音频 HAL。core 一侧实现 `android.hardware.audio.core IModule/default`，effect
一侧实现 `android.hardware.audio.effect IFactory/default`，两者都以 `vendor: true` 编成
独立的 vendor 可执行文件。

## 来源与改动

源码来自 AOSP `hardware/interfaces/audio/aidl/default`，`android-16.0.0_r4`。上游文件头
保留 Apache-2.0，本项目新增与修改的部分按 GPL-3.0-or-later 贡献，改动处标 `[AoLoA]`。

| 改动 | 落点 |
|:--|:--|
| 四颗 TFA9874 的上电与槽位 | `alsa/SmartPa.cpp`，由 `ModulePrimary.cpp` 与 `StreamAlsa.cpp` 调用 |
| q6 后端的 DAI 路由 | `alsa/Route.cpp`、`alsa/Route.h`，由 ALSA 流层在 start 与 standby 时调用 |
| 流层连接路由与功放时间戳 | `alsa/StreamAlsa.cpp`、`include/core-impl/StreamAlsa.h` |
| 设备地址不再被上游默认值覆盖 | `XsdcConversion.cpp` |
| effect 配置改为在 `/vendor/etc` 下查找 | `EffectMain.cpp` |
| 模块名加 `dby` 后缀，避免与树内同名模块冲突 | `Android.bp` |
| rc、VINTF 片段与策略配置 | `shared/vendor/audio.rc`、`audio-effect.rc` 等 |

`alsa/` 一层是本机改动最集中的地方。`Route.cpp` 的控件序列按 LoA 的 UCM
（`alsa-ucm-conf` 的 `Qualcomm/sm8250/DBY-W09/HiFi.conf`）写出：AOSP 的 ALSA 后端只负责
PCM，把 ADM 前端连接到具体后端这一步由厂商 HAL 自己完成。卡 0 的 PCM0 是 MultiMedia1
播放（后端 `PRIMARY_TDM_RX_0` 的四槽 TDM），PCM1 是四路模拟麦克风的采集（后端
`TX_CODEC_DMA_TX_3`）。端口与路由写在 `/vendor/etc/audio_policy_configuration.xml`，
HAL 与 AudioPolicyService 读同一份。

## 模块

参考实现把模块类型编进同一个可执行文件，运行时按策略配置里的模块表逐个
`IModule/<名字>` 注册（`main.cpp` 的 `createModule()`）。本目录保留四类实现：

| 类型 | 源码 | 本机的使用情况 |
|:--|:--|:--|
| `primary`（XML 里的名字，映射到 `default`） | `primary/`、`ModulePrimary.cpp` | 已配置，扬声器与内置麦克风 |
| `usb` | `usb/` | 已编译，策略里没有声明，USB 声卡接入时没有模块实例 |
| `bluetooth` | `bluetooth/` | 已编译，策略里没有声明，蓝牙音频交给 GSI 自己的通路 |
| `r_submix` | `r_submix/` | 已编译，策略里没有声明，屏幕录制与远程投音没有声音 |

`stub/` 与 `deprecated/` 是参考实现的一部分，供 MMAP 与 offload 的桩实现使用，随
`primary` 一起编。策略配置里只有一个 `primary` 模块，其余三类要在
`audio_policy_configuration.xml` 里补 `<module name="usb|bluetooth|r_submix">` 才会注册；
补上之前框架不会枚举到 `IModule/usb`、`IModule/bluetooth` 与 `IModule/r_submix`。

## 功放

四颗 TFA9874 接在 `/dev/i2c-3` 上，地址 0x34 至 0x37，与无线充电的 MT5727 共用一条
总线。芯片不在 ALSA 的流模型里：它要在 TDM 时钟启动之后才保持上电，播放停止后要
断电，TDM 槽位要随屏幕朝向改写。此前这三件事由 LoA 的 `loaf-smartpa.py` 在系统侧完成，
`alsa/SmartPa.cpp` 把它们搬进 HAL，判据与寄存器语义保持一致：

- 上电：`StreamAlsa::outputIoThread()` 写出第一帧之后记录一次时间戳，工作线程据此写
  `POWER_ON_L` 场景。提前上电时芯片会在下一次读取时清掉 AMPE 位，上电因此要等
  PCM 进入 RUNNING 之后再执行。
- 断电：最后一帧之后等半秒再写 `POWER_OFF_L`，短促的间歇不来回断电。
- 槽位：按 `IModule::updateScreenRotation()` 给出的角度改写 0x26，TDMSPKS 与 TDMDCS
  两个字段写入不同的值；两个字段指向同一个槽时芯片报告 TDMLUTER 并停止输出。
- 监控：工作线程轮询 0x00 的 AMPE 位，TDM 时钟中断导致掉电时重新上电。

寄存器序列来自 `/vendor/etc/audio/nxp/tfa9874_0..3_configs.xml`（原厂配置，随
`just blobs` 取回）。配置读取失败或 I2C 设备无法打开时只告警并停用功放，音频其余路径照常。

## core 与 effect 成对

AudioFlinger 的 `FactoryHal::createPreferredImpl()` 要求 core 与 effect 两族 HAL 的
类型与主版本一致。只有 AIDL core 而没有 AIDL effect 时它返回空指针，audioserver 在
`onFirstRef()` 里解引用，每 5 秒一次 SIGSEGV；反向缺 core 同样如此。两份可执行文件
因此一起编译、一起安装、一起由 rc 拉起，缺少任一族都会让 audioserver 无法启动。

本机没有音效库，`/vendor/etc/audio_effects_config.xml` 的两个列表都是空的，
`IFactory` 注册成功但 `queryEffects()` 查询不到任何效果，音效与空间音频不可用。

## AIDL V3 与两个 FCM

接口版本固定为 V3：GSI（Android 16，CP11.251209.009.A1）的 audioserver 链接的是
`android.hardware.audio.core-V3-ndk.so`，V4 新增的 `createMmapBuffer` 在 GSI 侧不存在，
链接 V4 时 HAL 无法启动。两份框架兼容矩阵都接受 V3：

| 兼容矩阵 | core 版本范围 | effect 版本范围 |
|:--|:--|:--|
| `compatibility_matrix.202504.xml`（Android 16） | 1 至 3 | 1 至 3 |
| `compatibility_matrix.202604.xml`（Android 17） | 1 至 4 | 1 至 3 |

矩阵给出范围，V3 落在两边的交集里，同一份 HAL 因此可以同时供给两个代次的 GSI。换成
V4 需要等 GSI 侧先携带并链接 `core-V4-ndk`。

## 产物与依赖闭包

配方 `dby-w09/aosp16` 的 `audio` 单元声明十二个产物：两个可执行文件（core 与 effect
服务）与十个 `lib64/*.so`。十个库都是 NEEDED 闭包的一部分：GSI 的 `/system/lib64`
对 vendor 命名空间只开放 LLNDK，AIDL 接口库与 media 侧的依赖都不在其中，所以各自编译一份
放进 `/vendor/lib64`。

| 库 | 来源 |
|:--|:--|
| `android.hardware.audio.core-V3-ndk.so` | core 接口 |
| `android.hardware.audio.core.sounddose-V3-ndk.so` | sounddose 接口 |
| `android.hardware.audio.effect-V3-ndk.so` | effect 接口 |
| `android.media.audio.eraser.types-V1-ndk.so` | effect 链上的类型库 |
| `libalsautilsv2.so` | ALSA 设备描述与代理 |
| `libaudio_aidl_conversion_common_ndk.so` | AIDL 与 audio 公共类型的转换 |
| `libaudioaidlcommon.so` | audio 公共类型 |
| `libstagefright_foundation.so` | media 侧基础库 |
| `android.hardware.bluetooth.audio-impl.so` | 蓝牙音频 provider 工厂 |
| `libbluetooth_audio_session_aidl.so` | 蓝牙音频会话；vendor 分区那份版本较旧，用同一次构建的产物替换 |

清单同时记在 `shared/lists/vendor-hal.list` 的 `audio-root` 段。

## 文件

| 文件 | 内容 |
|:--|:--|
| `main.cpp` | core 服务的入口，注册 `IConfig/default` 与策略表里的各 `IModule` |
| `EffectMain.cpp` | effect 服务的入口，注册 `IFactory/default` |
| `Module*.cpp`、`Stream.cpp`、`Configuration.cpp` 等 | 参考实现的模块、流与配置层 |
| `alsa/` | ALSA 后端与 SmartPa |
| `primary/`、`usb/`、`bluetooth/`、`r_submix/`、`stub/`、`deprecated/` | 各模块的实现 |
| `Android.bp` | 两个模块的构建声明，`cpp_std` 为 `gnu++20` |

更新时间：2026-12-13 08:53 +08:00
