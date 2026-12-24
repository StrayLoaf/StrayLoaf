# AOSP 16 QPR2（DBY-W09）

更新时间：2026-12-24 18:48 +08:00

AOSP 16 QPR2 为华为 MatePad 11 2021（`DBY-W09`）上的 Android 系统镜像，配方名为
`dby-w09/aosp16`。system 来自 AOSP 官方 arm64 GSI，vendor 分区由本仓库构建，内核为自编
CoWave-Fall ACK 6.18（`uname -r` 为 `6.18.39-r4`），烧写目标为 `super` 动态分区。原厂 HarmonyOS 仍可正常启动。

GSI 构建号：`CP11.251209.009.A1`

## 支持情况

| 功能 | 状态 | 说明 |
|:--|:--|:--|
| 系统启动 | 可用 | super 内 system、vendor 与 vendor_dlkm 三段，首阶段 init 切根后交给 GSI |
| 显示 | 可用 | 双 DSI，1600 x 2560，hwc3 与 minigbm |
| 触摸 | 可用 | Novatek N9Z，五点与手掌抑制；AFE 就绪后 SPI 取帧时钟由 9.6 MHz 提升到 19.2 MHz，连续读帧失败时回退 |
| 触控笔 | 可用 | M-Pencil 3，蓝牙 HID 与面板坐标合并；HPP3.0 会话、悬停、压力与橡皮已接入，倾斜角待实现 |
| GPU | 可用 | Adreno 650，Turnip 渲染，SwiftShader 备用 |
| NPU（CDSP） | 可用 | Hexagon 计算 DSP，原厂 `cdsp.mdt` 与分片由 `qcom_q6v5_pas` 启动，FastRPC 提供 `/dev/fastrpc-cdsp` 与 `/dev/fastrpc-cdsp-secure`；`cdsp-probe` 验证 `INIT_ATTACH` 与 `GET_DSP_INFO`，32 项属性中 5 项非零 |
| NPU（独立） | 进行中 | NPU230（PAS id 23），`npucc-sm8250` 与 `qcom-npu` 启动原厂 `npu.mdt` 并注册 `/dev/msm_npu`；`npu-probe` 验证固件启动、属性查询、HFI 回环、掉电重启与 dma-buf 32 位地址映射，退出码 0；网络模型执行待验证 |
| 音频 | 可用 | 四路扬声器与四路模拟麦，ADSP |
| Wi-Fi | 可用 | QCA6391，ath11k |
| 蓝牙 | 可用 | QCA6391，磁吸键盘与触控笔 |
| 传感器 | 可用 | 加速度计与环境光，SDSP 经 hexagonrpcd |
| 定位（GNSS） | 可用 | 板载 Airoha AG3335，经 QUPv3 SE0 四线 UART 连接；AIDL V6 GNSS HAL 直控 `/dev/airoha_gps` 与 `/dev/ttyHS1`，主机不携带固件镜像。NMEA 回调已验证，室内无卫星；当前固件为 L1 单频版，GPS/GLONASS/Galileo/BeiDou/QZSS 可用，L5 与 NavIC 要换固件包。 |
| 电池与充电状态 | 可用 | 本项目自编的 Health HAL 与存储支，插拔由 SMB5 的输入中断通知，另每 60 秒一份心跳 |
| 快充与 PD 输入控制 | 可用 | 新增 `pm8150b-fast-charge` 与 PM8150B Type-C sink 节点，覆盖 SMB5 输入限流、PD 5V/9V 合同、RT8979 ACCP、FCP 9V 降压与 RT9759 SCP 直充；实机原装 40W 适配器确认 SCP 直充（约 9V/2.25A、电池侧约 4A）与拔插恢复，PD 适配器确认固定 9V/1.5A 降压充电（VBUS 约 9V，电池侧约 1.5–2A），FCP 留待对应适配器验证 |
| 硬件时钟（RTC） | 可用 | PM8150 的 `rtc-pm8xxx` 与 SDAM offset 驱动经首阶段模块加载，开机时用 RTC 设置系统时间，NTP 与手动校时经 `/dev/rtc0` 回写偏移槽，与原厂系统共用时间基准 |
| 休眠与唤醒 | 待实机复验 | `s2idle` 挂起前由 `qcom_q6v5_pas` 停止 SLPI，恢复时重新加载缓存固件；sensors HAL 保持 `ISensors` 注册并重连 SSC；电源键双击启动相机手势已关闭。驱动与资源已接入，待重新开烤并刷入后复验唤醒耗时。 |
| 指示灯与震动 | 可用 | PM8150L 多色 LED 与 ERM 马达 |
| 摄像头 | 可用 | 前后摄通过 CAMSS 与 libcamera 后端接入，预览、JPEG 与自动对焦可用，标定属于后续阶段 |
| 视频硬件解码 | 可用 | `MediaCodec` 一侧（`c2.v4l2.*`）的 H.264、HEVC 解码与容器播放已通过，I/P/B、多 slice、AUD、开放 GOP 与隔行 MBAFF 码流与软件解码逐帧一致；设备节点编号随启动变化，组件与 ueventd 已适配 |
| 蜂窝网络 | 不支持 | 本机型为 Wi-Fi 版 |
| 自动时区 | 可用 | 本机型没有蜂窝网络，自动时区由自建定位时区 provider（`org.strayloaf.dby.timezone`）提供：每 30 分钟单次 GPS 定位加离线边界表。用北京坐标 mock 实测自动写入 `Asia/Shanghai`，置信度 100；真实定位待室外确认。 |
| TEE | 可用 | 硬件 TEE 通道与 Keymaster 4.0 HIDL 服务已接入，Android 侧使用硬件密钥服务 |

## HAL

vendor 侧的 HAL 有两类来源：来自模拟器镜像的参考实现，与随仓库源码编译的实现。

| 单元 | 来源 | 说明 |
|:--|:--|:--|
| KeyMint、power、Wi-Fi、蓝牙、图形栈 | 导入 | 来自 Android 36 模拟器镜像的 vendor 分区，落在 `pantry/dby-w09/hal/reference/` 下 |
| lights、vibrator、usb、health、sensors、audio、gnss | 自编 | 源码在 `recipe/dby-w09/StaryLoaf-HAL/hal/`；audio 为 AOSP AIDL 参考实现的设备化复刻，health 为本项目按 PM8150B 的节点重写的实现，gnss 直控 AG3335 串口与电源节点 |
| timezone（定位时区 provider） | 自编 | 源码在 `recipe/dby-w09/aosp16/service/timezone/`，以普通 APK 装进 `/vendor/app/StrayLoafTimeZone/`；离线边界表由 `tools/host/tz-boundary-compact.py` 生成 |
| media（Venus 的 Codec2 组件，`c2.v4l2.*`） | 自编 | 源码在 `recipe/dby-w09/StaryLoaf-HAL/hal/media/`，来自 AOSP `external/v4l2_codec2`；阶段目录落在 `vendor/strayloaf/dby-w09/hals/video`，因为 `libchrome` 的 visibility 只对 `//vendor` 开放 |
| camera（libcamera 后端与 AIDL CameraProvider V1） | 自编 | 源码在 `recipe/dby-w09/StaryLoaf-HAL/hal/camera/`，含上游 libcamera 0.8.0 与 provider；由 `build.script` 用 NDK 独立交叉编译，不经 Soong；M0 已注册 `internal/0` 并枚举前后摄，见该目录 `README.md` |
| display-overlay、device-overlay | 自编 | 框架配置覆盖包，源码在 `recipe/dby-w09/aosp16/service/` |

参考实现按清单从 `pantry/dby-w09/hal/reference/` 导入，与编译无关。自编单元有两条途径，由 `--hal`
选择，`fetch` 与 `bake` 都接受这个选项；配方为每个单元同时声明 `build.soong`（覆盖包为
`build.apk`，camera 为 `build.script`）与 `prebuilt`：缺省现场编译，`--hal prebuilt` 时改为
从 `pantry/dby-w09/hal/prebuilt/` 下的预制目录导入。audio 的预制件还要按 NEEDED 闭包补齐 vendor
变体库，需要的库在配方 `audio` 单元的 `build.soong.modules` 里列出；复制与复核步骤见
[加工段](../oven.md#编译)。每个单元的预制目录名写在自身 `module.yaml` 的 `prebuilt`，位于 `pantry/dby-w09/hal/prebuilt/`：
代际模块按 `audio@36`、`audio@37` 等名称分开，其它单元使用 `accessory`、`device-overlay`、
`display-overlay`、`timezone`、`displayquality` 与 `health` 等目录名。

内核、设备树与树外模块由独立配方 `dby-w09/ACK-6.18-Loaf` 构建，本配方在 `depends` 中声明
并以 `@artifacts:dby-w09/ACK-6.18-Loaf@` 读取产物；构建 profile 由 `gloves bake --profile`
选择，缺省 `dev` 的 `/proc/version` 身份为 `CoWave-Fall@StrayLoaf`，`release` 身份为
`DBY-W09@StrayLoaf`。内核与全部模块使用 `pantry/dby-w09/keys/cowave-fall/` 下的同一套密钥
签名，树外模块汇总为 `dlkm/modules`，写入 `vendor_dlkm` 分区，由 `dlkm` 模块的 init 服务在
`on fs` 阶段加载。

health 由本项目自编（`IHealth/default`，AIDL V4；存储支 `IStorage/default`）：直接读
`pm8150b_battery` 导出的 sysfs 节点，插拔由内核的 SPMI 中断推送 uevent 后立即重读，另外
每 60 秒一份心跳。字段映射与不支持项列在 Health 单元说明。参考实现的二进制不再进镜像。
本配方没有 display quality 桩。

### 途径一：在 AOSP 树里编译

`--hal source` 为默认值。编译需要一棵执行过 `lunch aosp_arm64` 并完成一轮编译的 AOSP 树，位置
按配方 `build.soong.tree`、`inputs.toolchain.aosp_tree`、环境变量 `STRAYLOAF_AOSP_TREE`、
`/mnt/aosp` 的顺序查找。在仓库根目录执行：

```bash
cd /mnt/aosp && source build/envsetup.sh && lunch aosp_arm64

export STRAYLOAF_AOSP_TREE=/mnt/aosp
gloves fetch dby-w09/ACK-6.18-Loaf
gloves fetch dby-w09/aosp16
gloves bake dby-w09/aosp16 --profile dev --answer 'bd-address=02 00 00 00 00 01'
```

### 途径二：使用预制 HAL

`--hal prebuilt` 时自编 HAL 单元改从现成目录导入，这些单元的源码同步与 soong/apk 编译环节
一并略过；内核与树外模块仍由 `dby-w09/ACK-6.18-Loaf` 产出。预制目录位于 `pantry/dby-w09/hal/prebuilt/`
下，名称见各模块 `module.yaml` 的 `prebuilt` 字段：

```bash
gloves fetch dby-w09/ACK-6.18-Loaf
gloves fetch dby-w09/aosp16
gloves bake dby-w09/aosp16 --hal prebuilt --profile dev --answer 'bd-address=02 00 00 00 00 01'
```

首次使用时可先按途径一编译一次，再把 `out/oven/dby-w09/aosp16/mix/artifacts/<角色>/` 整棵
复制到对应的预制目录，步骤与复核命令见[加工段](../oven.md#编译)。

## 使用方法

### 1. 准备材料

材料来自设备本身，由使用者另行准备。分区镜像放在仓库根的 `dump/`，其余材料放在
`pantry/dby-w09/raw/` 下：

| 文件 | 来源 |
|:--|:--|
| `recovery_vendor.img` | 设备的 vendor 分区转储 |
| `ramdisk-partition.img` | 原厂 `ramdisk` 分区转储，带 AVB footer；`serve` 每轮写回，footer 被覆盖时 ABL 判定 `Unbootable` |
| `blobs/touch-pen/`、`blobs/sensors/`、`blobs/audio/` | 原厂固件与校准数据 |
| `blobs/venus/` | Venus 固件，用 `tools/host/qcom/dby-w09/venus-firmware.py` 从 `dump/loaf/modem.img` 抽出 |
| `blobs/cdsp/` | CDSP 固件，用 `tools/host/qcom/dby-w09/cdsp-firmware.py` 从 `dump/loaf/modem.img` 抽出 |
| `blobs/npu/` | 独立 NPU 固件，用 `tools/host/qcom/dby-w09/npu-firmware.py` 从 `dump/loaf/modem.img` 抽出 |
| `aosp_arm64-exp-CP11.251209.009.A1-14840729-59a822d9.zip` | AOSP 官方 arm64 GSI |
| `android-36-default-arm64.zip` | SDK 模拟器镜像，用于首阶段 init |
| `Huawei865870_devprg.elf` | EDL programmer，写入 super 时使用 |
| `~/.android/adbkey.pub` | adb 公钥，装进 vendor 供 adbd 认证 |

`dump/` 属于本机数据，不入版本库。材料齐备后分别同步内核配方与 Android 配方：

```bash
gloves fetch dby-w09/ACK-6.18-Loaf
gloves fetch dby-w09/aosp16
```

### 2. 开烤

`dby-w09/aosp16` 的 `depends` 声明了 `dby-w09/ACK-6.18-Loaf`，bake 先自动执行内核配方的
完整阶段并复用其已有 crumb，profile、`--answer` 与 `--hal` 沿用父配方：

```bash
gloves bake dby-w09/aosp16 --profile dev --answer 'bd-address=02 00 00 00 00 01'
```

内核配方留有蓝牙控制器地址的占位值，`--answer` 给出的数值会传给依赖配方并替换
`oeminfo` 里的小端字节序地址。单独开烤内核配方同样可用：

```bash
gloves bake dby-w09/ACK-6.18-Loaf --profile dev --answer 'bd-address=02 00 00 00 00 01'
```

自编 HAL 默认在 AOSP 树里编译，改用预制产物时加 `--hal prebuilt`，两条途径见 [HAL](#hal)
一节。

产物在 `out/loaf/dby-w09-aosp16-<id8>/`；`gloves list` 列出已有的 loaf，`gloves verify
<loaf_id>` 重算哈希与记录对照。

### 3. 写入设备

设备停在 EDL 时，配方声明的步骤依次为：把 `boot.img` 与板级 DTB 同步进 esp、写入 `super`
开头的 132 KiB 元数据、覆盖 vendor 与 vendor_dlkm 的 extent、写回原厂的 `ramdisk` 分区、
抹除 `misc`，最后复位进入 EDK2。`dtbo` 分区保持原厂镜像，写入步骤中省略这一项。先查看计划，再执行写入：

```bash
gloves serve <loaf_id> --channel edl --dry-run
gloves serve <loaf_id> --channel edl
```

esp 由多套系统共用，写入采用差异写：工具读回设备上的 FAT32，把 `/aosp/boot.img` 写入读回
的副本，逐 4 KiB 比较后只回写变更段。其他系统放入的文件（WinPE 的 `/EFI/`、SimpleInit 的
启动配置）因此原样保留。分区尚无文件系统时，第一次建立整片：

```bash
gloves serve <loaf_id> --channel edl --init-esp
```

这一条会抹除整块 esp，仅在更换过分区表、卷标失配时使用。

元数据局部写要求设备上的成员布局与本地产物一致。vendor 容量在配方里固定为 256 MiB，
布局因此在各轮次间保持稳定；更换 GSI 或调整成员尺寸后布局变化，工具会终止并提示整片写入：

```bash
gloves serve <loaf_id> --channel edl \
  --override 'edl=[{flash: super, partition: super}, {erase: misc}, {reboot: system}]'
```

覆写路径相对配方的 `serve` 段，允许改写的范围见 [命令行](../cli.md#serve)。

开发期间 aosp16 的 vendor 与 vendor_dlkm 成员在 super 元数据里声明 `readonly: false`，
设备上的 dm 设备因此可写。进入系统后执行下面的步骤，清除 fs_mgr 设置的块设备只读标志，再 remount：

```bash
adb root
adb shell 'dev=$(awk "\$2 == \"/vendor\" { print \$1 }" /proc/mounts); \
           blockdev --setrw "$dev"; mount -o remount,rw /vendor'
```

之后可以直接用 `adb push` 把文件写入 `/vendor`。每次重启回到只读，需要重新执行；下一次写入
`super` 时手动推送的内容被镜像内容覆盖。

这条通道只用于开发。发布载荷前删除 vendor 成员的 `readonly: false`（缺省即
readonly），重新开烤并写入，再确认设备上的 `/vendor` 为只读：

```bash
adb shell 'dev=$(awk "\$2 == \"/vendor\" { print \$1 }" /proc/mounts); \
           mount | grep " /vendor "; blockdev --getro "$dev"'
```

`mount` 的输出行带 `ro`，`blockdev --getro` 输出 `1`。

### 4. 验收

验收前先执行 `adb root`：Venus 的两项要读取 `/sys/class/video4linux` 与 `/vendor/firmware`，
RTC 的两项要读取 `/sys/class/rtc/rtc0/since_epoch`，shell 域对这些位置没有读许可。

```bash
adb root
gloves taste <loaf_id>
```

检查项包括开机完成、RTC 设备与系统时间的一致性、`super` 块设备、vendor 挂载、Health 服务、
GNSS 服务、Venus 设备与固件，以及 `media-c2` 的 Codec2 store。`taste --dry-run` 只打印检查项。

### 5. 开启 120 Hz 刷新率

设置界面里没有刷新率入口，面板的 60、120 与 30 Hz 三个模式都由 HAL 上报。系统启动后执行：

```bash
adb shell settings put system peak_refresh_rate 120
adb shell settings put system min_refresh_rate 120
```

`min_refresh_rate` 把渲染下限提升到 120，SurfaceFlinger 随后切换到 120 Hz 模式。确认方式：

```bash
adb shell dumpsys display | grep -oE "mActiveModeId=[0-9]+|renderFrameRate [0-9.]+"
```

读到 `mActiveModeId=2` 与 `renderFrameRate 119.99985` 即生效。回退时把 `min_refresh_rate` 写为 0，回到默认的 60 Hz。两项设置保存在 `/data`，重启之后保留；擦除 userdata 或更换系统之后需要重新设置。固定 120 Hz 期间待机也按 120 Hz 扫屏，功耗高于默认状态。

## 常见问题

**开机动画停留且 adb 无法连接**

采集 `reserved3` 中的内核与首阶段日志快照。内核补丁 `95_strayloaf-rawlogdump.patch` 每秒把完整
log buffer 写入 LUN 0 的 `reserved3` 分区，单份快照覆盖写入，首阶段 init 与内核的输出均在同一份
正文中：

```bash
edl r reserved3 .tmp/reserved3.img --lun=0
uv run python tools/host/qcom/strayloaf_rawlogdump.py .tmp/reserved3.img > .tmp/boot.log
```

快照序号与正文长度输出到标准错误。设备处于 EDL 模式时执行回读命令；复位后分区保留最后一次写入
的快照。

开机完成且 adb 可用时，读取 `dmesg` 中 SELinux 的拒绝记录。vendor 策略在 `fetch` 时按当前 GSI
的平台策略生成；更换配方指向的 GSI 档案后，下一次 `fetch` 自动重生成，同名档案内容变化时重新
执行 `fetch --force`。生成结果的复用判定见[加工段](../oven.md#crumb-与复用)。

**换系统后 system_server 反复崩溃，`sys.boot_completed` 不置位**

`/data` 里仍留有上一套系统的包记录，PackageManager 扫描包时报
`There must be exactly one installer; found []`，每次初始化都会抛出异常。跨版本更换 GSI 之前擦除
userdata，再重新引导：

```bash
gloves serve <loaf_id> --channel edl --override 'edl=[{erase: userdata}, {reboot: system}]'
gloves serve <loaf_id> --channel edl
```

**弹出「There's an internal problem with your device」**

vendor 的兼容性声明与 system 不匹配。确认
`recipe/dby-w09/aosp16/vendor/vendor-manifest.xml` 与
`recipe/dby-w09/aosp16/vendor/vintf/compatibility_matrix.xml` 两份文件均存在，且 GSI
版本与配方声明的平台代次一致。

**adb 提示未授权**

`~/.android/adbkey.pub` 要在开烤前存在，它被装进 vendor 的 `etc/adb_keys`。

**提示 AOSP 树尚未执行 lunch**

自编 HAL 默认在 AOSP 树里编译，树内要先执行 `source build/envsetup.sh && lunch aosp_arm64`
并完成一轮编译。树的位置依次读取配方 `build.soong.tree`、`inputs.toolchain.aosp_tree`、环境变量
`STRAYLOAF_AOSP_TREE` 与 `/mnt/aosp`；改用现成产物时添加 `--hal prebuilt`。

**Wi-Fi 无法启动**

ath11k 的板级数据依赖设备自己的 `bdwlan` 文件。更换设备后要重新采集 `strayloaf_bdwlan.bin`
并更新配方里的 `hash`。

**super 无法写入**

`super` 容量在 `hardware.partitions.super` 声明为 16G。GSI 的 system 镜像变大时，按新的
镜像尺寸核对这一容量。

**触控笔连上后没有压感**

触控笔坐标来自面板，压感来自蓝牙。开烤内核配方时用 `--answer` 给出真实的蓝牙控制器地址。
