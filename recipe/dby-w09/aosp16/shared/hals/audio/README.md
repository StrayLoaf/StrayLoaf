# vendor/audio-hal

更新时间：2026-12-15 09:51 +08:00

DBY-W09 的音频 HAL。core 一侧实现 `android.hardware.audio.core IModule/default`，effect
一侧实现 `android.hardware.audio.effect IFactory/default`，两者都以 `vendor: true` 编成
独立的 vendor 可执行文件。

## 来源与改动

源码来自 AOSP `hardware/interfaces/audio/aidl/default`，`android-16.0.0_r4`。按根目录
`README.md` 的许可证说明，本单元沿用上游的 `Apache-2.0`：本目录的源码与 `Android.bp`
统一带 `SPDX-License-Identifier: Apache-2.0` 与 Apache License 2.0 文件头，上游文件保留
原版权行，`alsa/` 下新增的 `SmartPa.cpp`、`SmartPa.h`、`Route.cpp` 与 `Route.h` 使用
2026 The AoLoA Project 的版权行。改动处标 `[AoLoA]`。

| 改动 | 落点 |
|:--|:--|
| 四颗 TFA9874 的上电与槽位 | `alsa/SmartPa.cpp`，由 `ModulePrimary.cpp` 与 `StreamAlsa.cpp` 调用 |
| q6 后端的 DAI 路由 | `alsa/Route.cpp`、`alsa/Route.h`，由 ALSA 流层在 start 与 standby 时调用 |
| 流层连接路由与功放时间戳 | `alsa/StreamAlsa.cpp`、`include/core-impl/StreamAlsa.h` |
| 设备地址保留策略配置中的值，缺失时按麦克风类型补 `bottom` 或 `back` | `XsdcConversion.cpp` |
| effect 配置按默认搜索顺序查找，读取 `/vendor/etc` 下的文件 | `EffectMain.cpp` |
| 模块名加 `dby` 后缀，避免与树内同名模块冲突 | `Android.bp` |
| rc、VINTF 片段与策略配置 | `shared/vendor/audio.rc`、`audio-effect.rc` 等 |

`alsa/` 一层是本机改动最集中的地方。`Route.cpp` 的控件序列按 LoA 的 UCM
（`alsa-ucm-conf` 的 `Qualcomm/sm8250/DBY-W09/HiFi.conf`）写出：AOSP 的 ALSA 后端只负责
PCM，把 ADM 前端连接到具体后端这一步由厂商 HAL 自己完成。卡 0 的 PCM0 是 MultiMedia1
播放（后端 `PRIMARY_TDM_RX_0` 的四槽 TDM），PCM1 是四路模拟麦克风的采集（后端
`TX_CODEC_DMA_TX_3`）。端口与路由写在 `/vendor/etc/audio_policy_configuration.xml`，
HAL 与 AudioPolicyService 读取同一份。

## 模块

参考实现把模块类型编进同一个可执行文件，运行时按策略配置里的模块表逐个
`IModule/<名字>` 注册（`main.cpp` 的 `createModule()`）。本目录保留四类实现：

| 类型 | 源码 | 本机的使用情况 |
|:--|:--|:--|
| `primary`（XML 里的名字，映射到 `default`） | `primary/`、`ModulePrimary.cpp` | 已配置，扬声器与内置麦克风 |
| `usb` | `usb/` | 已编译，策略里未声明，USB 声卡接入时没有模块实例 |
| `bluetooth` | `bluetooth/` | 已编译，策略里未声明，蓝牙音频交给 GSI 自己的通路 |
| `r_submix` | `r_submix/` | 已编译，策略里未声明，屏幕录制与远程投音没有声音 |

`stub/` 与 `deprecated/` 是参考实现的一部分，供 MMAP 与 offload 的桩实现使用，随
`primary` 一起编。策略配置里只有一个 `primary` 模块，其余三类要在
`audio_policy_configuration.xml` 里补 `<module name="usb|bluetooth|r_submix">` 才会注册；
补上之前框架无法枚举到 `IModule/usb`、`IModule/bluetooth` 与 `IModule/r_submix`。

## 功放

四颗 TFA9874 接在 `/dev/i2c-3` 上，地址 0x34 至 0x37，与无线充电的 MT5727 共用一条
总线。芯片位于 ALSA 流模型之外：它要在 TDM 时钟启动之后才保持上电，播放停止后要断电，
TDM 槽位要随屏幕朝向改写。此前这三件事由 LoA 的 `loaf-smartpa.py` 在系统侧完成，
`alsa/SmartPa.cpp` 把它们搬进 HAL，判据与寄存器含义保持一致：

- 上电：`StreamAlsa::outputIoThread()` 每次成功写入后调用
  `SmartPa::notifyPlaybackRunning()` 刷新时间戳，工作线程据此写 `POWER_ON_L` 场景；仅在
  静音转为出声时唤醒工作线程。提前上电时芯片会在下一次读取时清掉 AMPE 位，上电因此要
  等待 PCM 进入 RUNNING 之后再执行。
- 断电：最后一帧之后等待半秒再写 `POWER_OFF_L`，短促的间歇保持上电。
- 槽位：按 `IModule::updateScreenRotation()` 给出的角度改写 0x26，TDMSPKS 与 TDMDCS
  两个字段分别写入各自的值；两个字段指向同一个槽时芯片报告 TDMLUTER 并停止输出。
- 监控：工作线程轮询 0x00 的 AMPE 位，TDM 时钟中断导致掉电时重新上电。

寄存器序列来自 `/vendor/etc/audio/nxp/tfa9874_0..3_configs.xml`。这一组文件由配方的
`audio-nxp` 单元从 `pantry:audio-nxp` 导入，安装时按 `tfa9874_*_configs.xml` 通配符铺进
`/vendor/etc/audio/nxp`。配置读取失败或 I2C 设备无法打开时只告警并停用功放，音频其余
路径照常。

## core 与 effect 成对

AudioFlinger 的 `FactoryHal::createPreferredImpl()` 要求 core 与 effect 两族 HAL 的
类型与主版本一致。只有 AIDL core 而没有 AIDL effect 时它返回空指针，audioserver 在
`onFirstRef()` 里解引用，每 5 秒一次 SIGSEGV；反向缺 core 同样如此。两份可执行文件
因此一起编译、一起安装、一起由 rc 拉起，缺少任一族都会让 audioserver 无法启动。

本机没有音效库，`/vendor/etc/audio_effects_config.xml` 的两个列表都是空的，
`IFactory` 注册成功但 `queryEffects()` 查询结果为空，音效与空间音频无法使用。

版本选择与两份框架兼容矩阵的对照见 [`../README.md`](../README.md) 的接口版本表。

## 依赖与启动

| 项 | 内容 |
|:--|:--|
| ADSP 固件 | 配方的 `adsp` 单元从 `pantry:adsp` 导入 `adsp.mdt` 与分片，铺到 `/vendor/firmware/qcom/sm8250/dby-w09/`；设备树的 `&adsp` 节点按 `firmware-name` 加载 |
| 校准块与拓扑表 | 六个文件导入到 `/vendor/firmware/qcom/sm8250/dby-w09/audio/`：`core_custom_topologies.bin`、`afe_custom_topologies.bin`、`afe_common_rx_acdb210_48k.bin`、`afe_common_tx_acdb102_8k.bin`、`adm_audproc_acdb210_48k.bin`、`adm_audvol_acdb210_48k.bin`；路径写在补丁 0009 的 `Q6ADM_FW_*` 与 `Q6AFE_FW_*` 宏里 |
| 内核补丁 | `0009-asoc-qcom-port-dby-w09-audio-chain.patch` 提供 q6 的 ADM、AFE、ASM 与 routing 改动、校准块加载和 APR 报文记录 |
| 功放配置 | 配方的 `audio-nxp` 单元从 `pantry:audio-nxp` 导入，按通配符铺进 `/vendor/etc/audio/nxp` |
| rc | `audio-dby-w09.rc` 定义 `vendor.audio-hal-aidl`，`audio-effect-dby-w09.rc` 定义 `vendor.audio-effect-hal-aidl` |

两个服务都以 `user audioserver` 运行，加入 `audio`、`media` 等组，带 `BLOCK_SUSPEND`、
`SYS_NICE` 与实时优先级。服务名要与 GSI 的 `/system/etc/init/audioserver.rc` 一致；
名字与 GSI 的清单出现差异时，audioserver 重启无法带动 HAL 重启，残留的 port config
会让新建输出流失败。

core 服务带 `onrestart restart audioserver`，HAL 重启时一并重启 audioserver。两个服务都标
`shutdown critical`，关机阶段保持运行到关机超时。

缺少 ADSP 固件时 q6 后端无法打开 PCM，播放与采集都没有声音；缺少校准块或拓扑表时
ADM 与 AFE 的初始化失败，同样没有声音。功放配置缺失或 I2C 总线无法打开时只停用功放，
其余音频路径照常工作。

## 产物与依赖闭包

配方 `dby-w09/aosp16` 的 `audio` 单元声明十二个产物：两个可执行文件（core 与 effect
服务）与十个 `lib64/*.so`。十个库都属于 NEEDED 闭包：GSI 的 `/system/lib64` 对 vendor
命名空间只开放 LLNDK，AIDL 接口库与 media 侧依赖均位于其外，因此各自编译一份放进
`/vendor/lib64`。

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
