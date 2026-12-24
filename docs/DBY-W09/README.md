# DBY-W09（华为 MatePad 11 2021）

更新时间：2026-12-24 19:35 +08:00

华为 MatePad 11 2021，型号 `DBY-W09`，高通骁龙 865（SM8250）平台，arm64 架构，Wi-Fi 版。面板 10.95 英寸，分辨率 1600 x 2560，支持 30、60 与 120 Hz 刷新率。原厂 HarmonyOS 可正常启动；本仓库提供引导固件、Android GSI、Arch Linux 与 recovery 载荷。

## 硬件功能

| 功能 | 硬件与说明 |
|:--|:--|
| 显示 | 10.95 英寸面板，1600 x 2560，30/60/120 Hz，支持亮度调节 |
| 触摸 | Novatek N9Z，五点触控与手掌抑制 |
| 触控笔 | M-Pencil 3，蓝牙 HID，支持压感、悬停与橡皮 |
| 磁吸键盘 | 蓝牙连接 |
| GPU | Adreno 650 |
| NPU | CDSP 计算 DSP 与独立 NPU230 |
| 音频 | 四路扬声器与四路模拟麦克风 |
| Wi-Fi | QCA6391 |
| 蓝牙 | QCA6391，连接触控笔与磁吸键盘 |
| 传感器 | 加速度计与环境光 |
| 定位 | Airoha AG3335，支持 GPS、GLONASS、Galileo、BeiDou 与 QZSS |
| 电池与充电 | 电量上报、快充与 PD 输入控制 |
| 硬件时钟 | RTC，与原厂系统共用时间基准 |
| 休眠与唤醒 | 系统挂起与唤醒 |
| 指示灯与震动 | 多色指示灯与 ERM 马达 |
| 摄像头 | 前后摄像头 |
| 视频硬件解码 | Venus，支持 H.264 与 HEVC |
| 自动时区 | GNSS 定位配合离线时区表 |
| TEE | 硬件 TEE 与密钥服务 |
| 蜂窝网络 | 本机型属于 Wi-Fi 版，无蜂窝硬件 |

## 系统支持情况

| 系统 | 配方 | 状态 | 适配要点 | 文档 |
|:--|:--|:--|:--|:--|
| EDK2 2026.03 | `dby-w09/edk2` | 可用 | 引导固件与共享启动菜单 |  |
| AOSP 16 QPR2 | `dby-w09/aosp16` | 可用 | AOSP 16 GSI 适配 | [AOSP16.md](GSI/AOSP16.md) |
| AOSP 17 | `dby-w09/aosp17` | 可用 | AOSP 17 GSI 与平板形态适配 | [AOSP17.md](GSI/AOSP17.md) |
| AOSP 18 | `dby-w09/aosp18` | 实验 | ACK 7.3 内核适配 |  |
| Pixel Tablet Android 17（MysticGSI） | `dby-w09/gsi-pixel17` | 可用 | 复用 AOSP 17 配置，处理 Pixel 专有服务并补充 GXP 支持 | [PixelTablet.md](GSI/PixelTablet.md) |
| HyperOS 4（Android 17） | `dby-w09/gsi-hyperos4` | 实验 | U-Boot 与 FIT 启动 |  |
| One UI 8（Android 16） | `dby-w09/gsi-oneui8` | 实验 | One UI 专用健康与显示质量适配 |  |
| Arch Linux（Linux 7.3） | `dby-w09/archlinux` | 可用 | 主线内核、SD 根文件系统与桌面环境选项 |  |
| Skyward 0.6.1 | `dby-w09/skyward` | 实验 | recovery 环境 | [skyward.md](skyward.md) |
| Windows on ARM | `dby-w09/woa` | 实验 | 引导链验证 |  |

- AOSP 16、AOSP 17 与 Pixel Tablet Android 17 上全部硬件功能可用；详细步骤见 [GSI 说明](GSI/README.md)。
- AOSP 18、HyperOS 4 与 One UI 8 处于实验阶段。
- Arch Linux 可用，桌面环境与文件系统格式可选。
- Skyward 提供 recovery 环境，支持显示、触摸、USB 与 adb。
- Windows on ARM 仅验证引导链装载。

## 设备文档

- [GSI 说明](GSI/README.md)：材料、构建、写入、验收与常见问题
- [AOSP 16](GSI/AOSP16.md)、[AOSP 17](GSI/AOSP17.md)、[Pixel Tablet Android 17](GSI/PixelTablet.md)
- [Skyward](skyward.md)：recovery 分区载荷、构建与升级
- [参考分区表](partition-table.md)：六个 LUN 的 GPT 条目、偏移、容量与用途
