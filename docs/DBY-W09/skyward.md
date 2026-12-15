# Skyward（DBY-W09）

Skyward 是使用 Rust 编写的 recovery，仓库为 [kirklin/skyward](https://github.com/kirklin/skyward)，
许可证 AGPL-3.0-or-later。这台平板上的配方名为 `dby-w09/skyward`，产出四份分区载荷，写入
`recovery`、`recovery_ramdisk`、`recovery_vendor` 与 `recovery_vbmeta`，由 ABL 的 recovery
流程启动。

上游提交：`v0.6.1` 之后的 `99785c2`（2026-11）。上游每推进一版，把配方里的 `ref` 更新、
补丁系列在该提交上重新通过后即可升级。

## 与原厂 recovery 链的关系

这台设备的 recovery 由三份分区拼合而成，ABL 读到 `misc` 的 `boot-recovery` 之后依次读入
`recovery`、`recovery_ramdisk`、`recovery_vendor`，解压内核，把三份 ramdisk 解为同一个
initramfs 再交接给内核。四份分区的内容如下：

| 分区 | 容量 | 内容 |
|:--|--:|:--|
| `recovery` | 128 MiB | ACK 6.18 的 `Image`（gzip 17.6 MB）、板级 dtb（132 KiB）、首段 ramdisk 与它叠上的 43 个驱动模块、7 份固件，尾部按分区容量附未签名 footer |
| `recovery_ramdisk` | 36 MiB | 原厂 recovery 用户态，字节原样写入 |
| `recovery_vendor` | 24 MiB | 叠加层：原厂 322 项条目加 Skyward 的用户态，重打成 gzip newc |
| `recovery_vbmeta` | 1 MiB | 校验开关，`Flags=2`、无描述符 |

内核与设备树换用本仓库自编的 ACK 6.18，另外两份分区仍由厂商件构成：`recovery_ramdisk`
提供首阶段 init（其中带着 libmodprobe）与整个用户态，`recovery_vendor` 由本配方重打。
镜像段合计 37,232,640 字节，128 MiB 分区余量 90.7 MiB。

原厂 `recovery.img` 的头版本为 2，内嵌的四份设备树与 `recovery_dtbo` 覆盖表描述的是厂商内核的
驱动与绑定。换内核时这两段一并退出：覆盖表套在 ACK 6.18 的板级设备树上仅会改写本仓库写定的
面板与显示节点。头部其余字段逐项沿用原厂那一份——页大小 4096，`base` 为 0，内核、ramdisk、
tags 与 dtb 的偏移分别是 `0x8000`、`0x02000000`、`0x100` 与 `0x01f00000`，命令行沿用原厂的
423 字节条目（`earlycon` 指向 geni 串口，`androidboot.*` 由 init 从 `/proc/cmdline` 读）。

`recovery_vbmeta` 须与叠加层一起写入。原厂那份带 chain 描述符，检测到没有签名的叠加层即判定为
`OK_NOT_SIGNED` 并停止；关闭校验的那一份不带描述符，ABL 打印同一行之后照常交接。

## 内核与模块

内核与设备树取自 `dby-w09/aosp16` 的 mix 产物，配方以 `depends` 声明归属，用
`@artifacts:dby-w09/aosp16@/kernel/` 取字节：

| 产物 | 用途 |
|:--|:--|
| `Image`（44,313,088 字节） | 按 gzip 写进内核段，ABL 解压后按原厂头部的地址装载 |
| `dby-w09.dtb`（135,128 字节） | 板级设备树，写进 dtb 段 |
| `modules/lib/modules/<版本>/` | 驱动模块与索引，按本配方的清单取闭包 |

ACK 6.18 的编译量在全仓最大，recovery 与 Android 共用同一份二进制，因此配方自身不编内核。
板级补丁、设备树与 Kconfig 片段均位于 `recipe/dby-w09/aosp16/shared/` 下，更换内核版本时只改那一侧。

厂商内核把这些驱动内建，ACK 6.18 则把存储、显示、触摸与 USB PHY 编译为模块（板级片段的命名
约定是「板级必需且参与早期启动写 `=y`，候选 vendor_dlkm 写 `=m`」）。模块因此随首段 ramdisk
一同打包：原厂 recovery 的用户态来自 AOSP 的 init，它的 libmodprobe 在恢复模式读取
`/lib/modules/modules.load.recovery`，三份分区归档解为同一棵树，模块目录放入任一份中均可读取。

| 项 | 内容 |
|:--|:--|
| 清单 | `modules.list`：33 个直接声明的模块，依赖按 `modules.dep` 补齐后共 43 个 |
| 覆盖范围 | 引脚与 PMIC、时钟与互连、UFS 控制器与 QMP PHY、I2C 与 SPI、电源键、触摸、背光、dispcc 与 gpucc、msm 与面板、USB 高速 PHY |
| 排除项 | 音频、无线、视频编解码、传感器、指示灯：recovery 用不到 |
| 固件 | `novatek/NT36523_THP1300.bin`、`qcom/a650_sqe.fw`、`qcom/a650_gmu.bin` 与 `qcom/sm8250/a650_zap.{mdt,b00,b01,b02}` |
| 体积 | 43 个模块解开 42.4 MB，与底座归档、固件一起压缩成 18.6 MB |

固件随 ramdisk 走的原因：换内核之后 `request_firmware()` 只认 `/lib/firmware`，而厂商件把
它们放在 `/vendor/firmware`。`a650_sqe.fw` 取自上游 linux-firmware（原厂那份的版本字低于
`a6xx_ucode_check_version()` 对 a650 的门限），其余六份从原厂 `recovery_vendor.img` 里拆出，
落点集中在 `pantry/dby-w09/recovery-firmware/`，由 ramdisk 段的 overlay 整目录合入。

## 叠加层内容

由上游自带的打包器 `skyward-pack vendor` 生成，内容跟着 `device.toml` 走：

| 条目 | 说明 |
|:--|:--|
| `sbin/recovery` | Skyward 二进制，11.1 MB，aarch64-linux-android |
| `sbin/{7za,avbctl,resetprop,unzip,zstd}` | 指向 `recovery` 的符号链接，按启动名分派子命令 |
| `skyward/device.toml` | 配方里的 `device.toml`，即 Skyward 认识这台设备的唯一入口 |
| `skyward/KirkMono-Regular.ttf`、许可 | 终端的等宽字体 |
| `system/etc/init/skyward-mtp.rc` | 文件传输的 USB 功能配置 |
| `system/etc/init/skyward-usb.rc` | 把 `adb` 改为 `manufacture,adb` 的触发器，并把 `sys.usb.state` 写回 `adb` |
| `system/etc/init/skyward-adbd.rc` | 以 `u:r:recovery:s0` 重定义 adbd 的 override |
| `prop.default` | 剔除原厂的 `ro.secure`、`ro.adb.secure`、`ro.debuggable` 之后写入 0、0、1 |

界面字体直接引用 `recovery_ramdisk` 里的 `res/fonts/HarmonyOSHans-Regular.ttf`，叠加层
省略第二份字体。整份叠加层的 ramdisk 为 15.5 MB，24 MiB 分区余量充足。

`device.toml` 里的 `backlight_max` 随运行的内核确定：ACK 6.18 的 rt8555 驱动把面板的裸亮度
范围登记为 0..1023，原厂 HarmonyOS 的 lcd_kit 栈中为 3932，因此写为 1023。Skyward 在
`backlight_max` 大于 `max_brightness` 时直接终止启动。

## 构建

```bash
gloves bake dby-w09/aosp16 --stage mix   # 内核与模块的产物；已经烤过则跳过
gloves fetch dby-w09/skyward             # 同步上游源码，补齐 pantry 里的厂商件与固件
gloves bake dby-w09/skyward              # 编译并打包，产出四片载荷
gloves serve <loaf_id>                   # 经 EDL 写入四份分区，写后复位
```

宿主依赖分为两部分：aosp16 一侧的内核编译（`clang`、`lld`、`make`、`depmod` 与 AOSP 预编译
工具链），以及本配方一侧的 `rustup` 1.100.0 工具链（上游 `rust-toolchain.toml` 锁定的同一个
版本）、`cargo-ndk` 4.1.2 与 Android NDK r30（`30.0.16248370`，由 `ANDROID_NDK_HOME` 给出）。
配方在 `inputs.toolchain` 里声明 `rust` 与 `ndk`，开烤前会核对这些依赖是否就位。

构建脚本 `build.sh` 完成三项工作：为 aarch64-linux-android 编译 Skyward、编译宿主侧的
`skyward-pack`、由打包器把用户态叠入原厂 `recovery_vendor`。脚本为普通的 shell 程序，
调用方的环境在其中继续可见，`cargo` 与 `rustup` 因此能按 `HOME` 与 `CARGO_HOME` 定位各自
的组件；`SOURCE_DATE_EPOCH` 一类可复现变量仍由 `mix` 注入。

首段 ramdisk 在 bake 阶段合成：底座为 pantry 从原厂 `recovery.img` 拆出的 519,986 字节归档
（`fstab.qcom` 与 `system/bin/e2fsck`），其上叠加本配方的模块树与 `recovery-firmware/` 覆盖层，
整棵树 mtime 归一后用 cpio 打包为 gzip newc。产物字节由输入决定：内核 gzip 的时间戳归零，
模块与固件按内容指纹进入 bake 的输入，同一份原料与同一份源码重新开烤得到同一串字节。

## 上机验证

换内核之后要在设备上逐条确认，判据如下：

- 首阶段 init 的日志里出现 43 条模块加载，`/proc/modules` 里可见 `msm`、`ufs-qcom`、
  `novatek-n9z`；模块缺失时相应驱动的 probe 返回 `-ENOENT` 或 `-EPROBE_DEFER`。
- `dmesg` 里出现 `[drm] Initialized msm`，面板按 60 Hz 的首选模式点亮；面板驱动固件缺失时
  `msm` 的 component master 停留在 `adreno` 之前，整张 DRM 卡均无法建立。
- 触摸由 `novatek-n9z` 直接输出输入事件（协议 A 的多点），绕开 `huawei_thp` 与
  `aptouch_daemon`；`first_commit_after_ms` 与 `panel_turns_off` 这两项的经验来自厂商内核，
  更换内核后按实测结果调整。
- 背光上限读取 `max_brightness`，取值应为 1023；将面板亮度设为最大值后松开，亮度曲线由
  rt8555 的 CIE 1931 映射给出。

## 升级上游

九条补丁构成设备支持的全部改动，按用途分段：

| 补丁 | 内容 |
|:--|:--|
| 0001 | 配置段：恢复入口路径、`[interface]`、`[linux]`、`[usb]`、面板的 `refresh`/`backlight_max`/`first_commit_after_ms`/`panel_turns_off` |
| 0002 | `skyward-bootimg`：gzip newc 的读写与版本 0 的 boot 头 |
| 0003、0004 | `skyward-linux`：Linux 包解析与命令行生成，连同它带来的锁定项 |
| 0005 | `skyward-pack`：`vendor`、`overlay`、`linux` 三个子命令 |
| 0006 | 输入：协议 A 的多点触摸，以及 `EVIOCGMTSLOTS` 被拒时改用轴状态 |
| 0007 | 界面：面板按首选模式运行、背光上限由配置给出、首帧等到触摸 daemon 握手之后、熄屏最深只到 LP2 |
| 0008 | `skyward-sys`：`mem_sleep` 与 uevent socket 被拒时记录 kmsg 并继续 |
| 0009 | 二进制：A-only 设备跳过槽位流程，程序与字体路径取自配置 |

换 `ref` 的流程：检出上游新提交，补丁按顺序应用，`cargo ndk` 与 `cargo clippy` 通过，
配方重新开烤一次之后上机复验画面、触摸与 adb。补丁与上游冲突时在补丁中调整，配方文件保持原样。

## 已知限制

- 面板熄屏最深只到 LP2 休息这一条来自厂商内核的实测，ACK 6.18 的面板驱动是否支持从
  off 回到 on 仍要测量；`panel_turns_off` 因此暂时保持 `false`。
- `recovery` 域读不到 `/proc/uptime`、`/dev/kmsg`、`/sys/touchscreen/*`、`/dev/thp` 与
  `/metadata`，内核日志改走 `klogctl` 的 READ_ALL。
- 面板的 120 Hz 模式在厂商内核上不出画面，ACK 6.18 上同样按首选模式运行，未做对比。
- 分区表重写后 `userdata` 起点移动，首次启动 Android 会提示抹除数据；这一条与本配方无关。
- 回退原厂 recovery：`dump/loaf/` 里的四份原厂镜像逐个写回即可，`misc` 的命令字段用
  EDL 抹除。

更新时间：2026-12-14 05:10 +08:00
