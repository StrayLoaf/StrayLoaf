# Skyward（DBY-W09）

更新时间：2026-12-24 19:20 +08:00

Skyward 使用 Rust 编写，作为 recovery，上游仓库位于 [kirklin/skyward](https://github.com/kirklin/skyward)，许可证 `AGPL-3.0-or-later`。本机配方名为 `dby-w09/skyward`，产出四份分区载荷，经 ABL 的 recovery 流程启动。

配方 `version` 取值 `v0.6.1`，`ref` 取值 `99785c206255ca791ecbda7babbb6be8f42b0d2b`。

## 分区载荷

| 分区 | 容量 | 内容 |
|:--|--:|:--|
| `recovery` | 128 MiB | ACK 6.18 内核、板级设备树、首阶段 ramdisk 与固件 |
| `recovery_ramdisk` | 36 MiB | 原厂 recovery 用户态，原样保留 |
| `recovery_vendor` | 24 MiB | 原厂 recovery_vendor 内容叠加 Skyward 用户态 |
| `recovery_vbmeta` | 1 MiB | 校验开关 |

内核与设备树复用 ACK 6.18 产物，模块与固件随首阶段 ramdisk 打包。设备配置位于 `recipe/dby-w09/skyward/`。

## 构建与写入

```bash
gloves fetch dby-w09/ACK-6.18-Loaf
gloves bake dby-w09/ACK-6.18-Loaf --stage mix --profile dev --answer bd-address=<蓝牙地址>
gloves fetch dby-w09/skyward
gloves bake dby-w09/skyward
gloves serve <loaf_id>
```

宿主依赖与工具链版本见配方 `inputs.toolchain`，开烤前由工具核对。`gloves serve` 经 EDL 写入 `recovery_vbmeta`、`recovery`、`recovery_ramdisk`、`recovery_vendor`，随后复位进入系统。

## 上机验证

- 首阶段模块加载完成。
- 面板正常点亮，画面正常。
- 触摸与 adb 正常。
- 背光上限达到 1023。

## 升级上游

更新配方中的上游提交，维护 `recipe/dby-w09/skyward/patches/` 中的设备补丁，重新执行 `gloves fetch dby-w09/skyward` 与 `gloves bake dby-w09/skyward`，随后上机复验画面、触摸与 adb。

## 已知限制

- 面板熄屏最深仅到 LP2 状态；ACK 6.18 面板驱动从熄屏到点亮的行为尚未测量，`device.toml` 中 `panel_turns_off` 暂时保持 `false`。
- `recovery` 域对部分内核接口与调试节点无读取权限。
- 面板 120 Hz 模式在厂商内核与 ACK 6.18 上均按首选模式运行，尚未对比。
- 分区表变更后 `userdata` 起始位置移动，首次启动 Android 会提示抹除数据。
- 回退原厂 recovery：将 `dump/loaf/` 中的 `recovery.img`、`recovery_ramdisk.img`、`recovery_vendor.img` 写回对应分区，并用 EDL 抹除 `misc`。
