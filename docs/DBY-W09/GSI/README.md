# GSI（DBY-W09）

更新时间：2026-12-24 19:20 +08:00

本目录收录华为 MatePad 11 2021（`DBY-W09`）上三套 GSI 的说明。材料、构建、写入、验收与常见问题集中在此；各系统的版本信息与差异见对应文档。

| 系统 | 配方 | 文档 |
|:--|:--|:--|
| AOSP 16 QPR2 | `dby-w09/aosp16` | [AOSP16.md](AOSP16.md) |
| AOSP 17 | `dby-w09/aosp17` | [AOSP17.md](AOSP17.md) |
| Pixel Tablet Android 17（MysticGSI） | `dby-w09/gsi-pixel17` | [PixelTablet.md](PixelTablet.md) |

## 支持情况

三套系统在 DBY-W09 上全部功能可用：显示、触摸、触控笔、GPU、NPU、音频、Wi-Fi、蓝牙、传感器、GNSS、电池与充电、RTC、休眠与唤醒、指示灯与震动、摄像头、视频硬件解码、自动时区与 TEE。本机型属于 Wi-Fi 版，无蜂窝硬件。

## 材料

设备材料由使用者自行准备。分区镜像与转储位于仓库根 `dump/`，手工材料位于 `pantry/dby-w09/raw/`。

| 材料 | 位置 | 说明 |
|:--|:--|:--|
| 原厂 `ramdisk` 分区转储 | `pantry/dby-w09/raw/ramdisk-partition.img` | 包含 AVB footer；`serve` 每轮写回 |
| 原厂 `recovery_vendor` 镜像 | `pantry/dby-w09/raw/recovery_vendor.img` | 固件与蓝牙板级数据来源 |
| 触摸、传感器、音频、视频、DSP、NPU 固件与标定 | `pantry/dby-w09/raw/blobs/` | 按系统配方取材 |
| 模拟器镜像 | `pantry/dby-w09/raw/android-36-default-arm64.zip` | 提供参考 HAL 与 AOSP 16 首阶段 init |
| Android 17 模拟器镜像 | `pantry/dby-w09/raw/android-37-default-arm64.zip` | 提供 AOSP 17 与 Pixel Tablet 首阶段 init |
| EDL programmer | `pantry/dby-w09/raw/Huawei865870_devprg.elf` | 写入 `super` 时使用 |
| adb 公钥 | `~/.android/adbkey.pub` | 装入 vendor 供 adbd 认证 |
| AOSP 16 GSI | `pantry/dby-w09/raw/aosp_arm64-exp-CP11.251209.009.A1-14840729-59a822d9.zip` | AOSP 16 配方 |
| AOSP 17 GSI | `pantry/dby-w09/raw/aosp_arm64-exp-CP4A.261205.010-16984108-d7a143cd.zip` | AOSP 17 配方 |
| Pixel Tablet GSI | `pantry/dby-w09/gsi/gsi-pixel17/system.img` | Pixel Tablet 配方 |
| Pixel GXP 材料 | `pantry/dby-w09/raw/blobs/gxp/` | Pixel Tablet 配方的库与固件 |

`dump/loaf/modem.img` 可通过 `tools/host/qcom/dby-w09/` 下的脚本抽取 Venus、CDSP 与 NPU 固件。具体材料条目与校验值以各配方 `inputs.pantry` 为准。

## 构建

```bash
gloves fetch dby-w09/ACK-6.18-Loaf
gloves fetch dby-w09/aosp16
gloves bake dby-w09/aosp16 --profile dev --answer bd-address=<蓝牙地址>
```

AOSP 17 将命令中的配方替换成 `dby-w09/aosp17`；Pixel Tablet 替换成 `dby-w09/gsi-pixel17`，其依赖配方由 `depends` 自动执行。三套 GSI 配方均未声明 `profiles`，只接受缺省 `dev`；`release` 由内核配方 `dby-w09/ACK-6.18-Loaf` 声明。`--answer` 提供蓝牙控制器地址等每机占位值，占位值清单见内核配方 `dby-w09/ACK-6.18-Loaf`。

自编 HAL 缺省在 AOSP 树中编译；`--hal prebuilt` 使用 `pantry/dby-w09/hal/prebuilt/` 下的预制产物。

## 写入设备

设备停在 EDL 模式后，先查看下发计划再执行：

```bash
gloves serve <loaf_id> --channel edl --dry-run
gloves serve <loaf_id> --channel edl
```

下发顺序：同步 ESP 中的引导文件、写入 `super` 元数据、覆盖 `vendor` 与 `vendor_dlkm` 的 extent、写回 `ramdisk` 分区、抹除 `misc`、复位进入系统。`dtbo` 保持原厂镜像。

ESP 由多套系统共用，首次建立或更换分区表后执行一次：

```bash
gloves serve <loaf_id> --channel edl --init-esp
```

该步骤抹除整块 ESP 并重建 FAT32，仅在分区尚无文件系统或卷标失配时使用。更换 GSI 后若 `super` 成员布局变化，元数据局部写会终止并提示整片写入，此时覆盖首个步骤：

```bash
gloves serve <loaf_id> --channel edl --override edl.0=\{flash:\ super,\ partition:\ super\}
```

开发期 `vendor` 与 `vendor_dlkm` 成员声明为允许写入；发布载荷前恢复缺省只读值，重新开烤并写入。

## 验收

设备启动后先开启 adb root，再执行配方检查项：

```bash
adb root
gloves taste <loaf_id>
```

检查项包括开机完成、SystemUI、RTC 设备与系统时间一致性、`super` 块设备、vendor 挂载、Health 与 GNSS 服务、Venus 设备与固件、CDSP 与 NPU 设备及固件、`media-c2` 组件库。`gloves taste <loaf_id> --dry-run` 只打印检查项。

## 开启 120 Hz

设置界面无刷新率入口，面板的 60、120 与 30 Hz 模式由 HAL 上报。系统启动后执行：

```bash
adb shell settings put system peak_refresh_rate 120
adb shell settings put system min_refresh_rate 120
```

确认方式：

```bash
adb shell dumpsys display | grep -oE mActiveModeId=[0-9]+
```

读到 `mActiveModeId=2` 表示已切换到 120 Hz。回退时把 `min_refresh_rate` 改成 0。两项设置保存在 `/data`，重启后保留；擦除 userdata 或更换系统后需要重新设置。

## 常见问题

- 开机动画停留且 adb 无法连接：读取 `reserved3` 中的内核与首阶段日志快照。设备进入 EDL 后执行 `edl r reserved3 .tmp/reserved3.img --lun=0`，再执行 `uv run python tools/host/qcom/strayloaf_rawlogdump.py .tmp/reserved3.img > .tmp/boot.log`。
- 换系统后 system_server 反复崩溃且 `sys.boot_completed` 未置位：擦除 userdata 后重新引导，使用 `gloves serve` 将 `serve.edl` 覆盖成擦除 `userdata` 与重启 `system` 两步。
- 弹出内部问题提示：vendor 兼容性声明与 system 相异。核对配方中的 `vendor-manifest.xml` 与 `vintf/compatibility_matrix.xml`，并确认 GSI 版本与配方 SDK 代次一致。
- adb 提示未授权：确认 `~/.android/adbkey.pub` 在开烤前存在。
- 提示 AOSP 树尚未执行 lunch：自编 HAL 的 `source` 途径需要已执行 `source build/envsetup.sh && lunch aosp_arm64` 的 AOSP 树，位置由 `STRAYLOAF_AOSP_TREE` 或配方指定；改用 `--hal prebuilt` 可跳过该步骤。
- Wi-Fi 无法启动：重新采集 `strayloaf_bdwlan.bin` 并更新配方中的校验值。
- `super` 无法写入：配方声明容量 16G；更换更大 GSI 时核对 `hardware.partitions.super`。
- 触控笔无压感：开烤时通过 `--answer` 提供真实蓝牙控制器地址。

## 相关文档

- [配方字段](../../recipe.md)
- [加工段](../../oven.md)
- [命令行](../../cli.md)
- [参考分区表](../partition-table.md)
- [Skyward](../skyward.md)
