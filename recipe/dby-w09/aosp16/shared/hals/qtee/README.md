# vendor/qtee

更新时间：2026-12-19 15:13 +08:00

`/dev/qseecom` 的最小客户端库、原始请求探针与 TEE 服务实现。`tee` 单元由 `build.sh`
交叉编译常驻监听者 `qtee-daemon` 与 Keymaster 4.0 HIDL 服务；内核侧的字符设备与 ioctl
来自 `../../patches/0014-qseecom-add-char-device.patch` 与
`../../patches/0016-qseecom-add-prng-clock-probe.patch`。

| 文件 | 内容 |
|:--|:--|
| `include/qseecom_client.h` | 九个 ioctl 的接口声明：lookup、send、监听者注册、注销、收、答，以及 tzlog、tzdiag、prng_clk，附结构与返回值约定 |
| `client.c` | 上述九个 ioctl 的封装（`open` 与 `close` 除外），错误统一转成 `-errno` |
| `devnode.c` | 首阶段自建 `/dev`：挂载 proc、sysfs、debugfs 与 tmpfs；`devnode_setup()` 只创建 `/dev/kmsg`，`devnode_ensure()` 在访问 `/dev/qseecom` 与 ssd 分区之前按需补出节点 |
| `modprobe.c` | 首阶段自行装载模块：按 `modules.load` 请求清单与 `modules.dep` 依赖顺序调用 `finit_module` |
| `smoke.c` | `qtee-smoke`：按探测脚本发送原始请求，监听者线程按需应答；`time` 模式按 TZ 时间服务协议（监听者 id `0xb`）应答 UTC 请求，另有 `tzlog`、`tzdiag`、`prngclk`、`clk`、`mmio`、`ls`、`cat`、`link` 与 `wait` 等诊断指令 |
| `Makefile` | 交叉编译成静态 aarch64 程序；`SRC` 提供内核 UAPI 头，`BUILD_DIR` 指定产物目录 |
| `build.sh` | 用 NDK 与 AOSP 的 `hidl-gen` 编译 `qtee-daemon` 与 `android.hardware.keymaster@4.0-service.dby` |
| `daemon.c` | 常驻监听者：注册时间监听者 `0xb` 与安全存储监听者 `0x3000`，按协议应答 UTC 与 SSD 请求 |
| `keymaster/` | Keymaster 4.0 HIDL 服务，把接口调用翻译为 `keymaster64` TA 报文 |

## 用途

`qtee-smoke` 只做三件事：把十六进制命令字原样交给 TA、把应答开头几个字节写进
日志、在 TA 请求时间或安全存储服务时按协议应答并打印请求内容。实现 HAL 之前可以用
它确认命令字、参数表布局，以及 `ssd`、`rpmb` 监听者是否被触发。`time` 监听者模式
（`listener 11 20480 time`）能让 `0x108` 完成五类密钥生成。

## TEE 单元

`build.sh` 以 NDK 交叉编译器与 AOSP 树中的 `hidl-gen` 构建 `qtee-daemon` 与
`android.hardware.keymaster@4.0-service.dby`，链接所需的 Keymaster HIDL 接口库由配方
`tee` 单元从 GSI system 镜像提取。`tee.rc` 在 `on fs` 启动 `qtee-daemon`，Keymaster 服务
属于 `early_hal` 类，等待时间与安全存储监听者就位后注册。

## 构建

当前仓库的构建入口是 `Makefile`，源码与头文件路径按 Makefile 所在位置推导：

```bash
make -f recipe/dby-w09/aosp16/shared/hals/qtee/Makefile \
  SRC=out/oven/dby-w09/aosp16/prepare/src/kernel/android17-6.18 \
  BUILD_DIR=.tmp/qtee-build
```

`SRC` 指向包含 `include/uapi/linux/qcom_qseecom.h` 的内核树，`BUILD_DIR` 下的
`qtee-smoke` 是产物。默认 `SRC` 是内核原料树 `ingredient/kernel/android17-6.18`，
默认 `BUILD_DIR` 是仓库根的 `.tmp/qtee-build`，两者都可以通过环境变量或 make 参数
覆盖。0014 与 0016 补丁由 `prepare` 阶段应用，原料树里还没有这份 UAPI 头，实际
编译时把 `SRC` 指向完成 `prepare` 的源码树
`out/oven/dby-w09/aosp16/prepare/src/kernel/android17-6.18`。交叉编译器默认为
`aarch64-linux-gnu-gcc`，链接方式为静态链接。

## 运行流程

以 `rdinit=/qtee-smoke` 运行时，探针先完成 init 本该完成的两件事：把 tmpfs 挂到
`/dev` 并创建 `/dev/kmsg`（内核未启用 `CONFIG_DEVTMPFS`），再把模块装载放到后台
线程。UFS 与它的 QMP PHY 都是模块，模块装载完成之前块设备保持缺席，
`rawdump_log` 也没有可写的分区。探针以非 PID 1 身份运行时跳过这两步。

日志写入 `/dev/kmsg`，由 `rawdump_log` 落到 rawdump 分区。脚本末行写
`action reboot` 时，探针收尾调用 `reboot(RB_AUTOBOOT)` 经 PSCI 复位，设备回到
U-Boot fastboot；读取日志需要再经 EDL 回读 rawdump。探测脚本默认是
`/qtee-cmds.txt`，可用 `--script` 指定。

## 探测脚本指令

| 指令 | 行为 |
|:--|:--|
| `app <名字>` | 按名字查询 app id，后续 `probe`、`raw`、`sweep` 使用这个 id |
| `listener <id> [sb大小] [observe\|ssd-ro:<设备>\|ssd-rw:<设备>]` | 注册监听者；共享缓冲区默认 20480 字节，模式默认 `observe` |
| `probe <名字> <十六进制字...>` | 按 32 位小端字发送一次请求 |
| `raw <名字> <十六进制字节串>` | 按字节发送一次请求，适用于长度非 4 的倍数的报文 |
| `sweep <版本表> : <补丁表>` | 按网格逐条发送 `0x116` 配置，值使用十进制或 `0x` 前缀 |
| `prngclk on\|off\|status` | 让 HLOS 持有或放开 PRNG 的 AHB 时钟，并输出时钟与寄存器状态 |
| `clk` | 只输出 `clk_summary` 里 prng、ce 相关行，省略时钟句柄获取，便于对照句柄本身的影响 |
| `mmio read <地址>...` | 经 `/dev/mem` 读取物理地址 |
| `mmio write\|or\|and <地址> <值>` | 写、置位、清位，先读回旧值再写入 |
| `ls <目录> [筛选词]` | 列出目录项，可按子串过滤 |
| `cat <文件>` | 逐行输出文本文件 |
| `link <路径>` | 输出符号链接的目标 |
| `wait <秒>` | 延后后面的请求 |
| `tzlog` | 读回用 SCM 登记给 QSEE OS 的 `qsee_log` 缓冲 |
| `tzdiag` | 经 `qcom_qseecom_dev.tz_diag_phys` 读取 TZBSP 诊断区；本机诊断区地址为 `0x14695000`，内核侧默认关闭 |
| `action halt\|poweroff\|reboot\|exec-init` | 探测结束后的动作，默认 `halt` |

`listener` 的三种模式：`observe` 只把请求写入日志；`ssd-ro` 按 libssd 的帧格式
应答 ssd 分区前 8 KiB 的读请求，写请求按失败应答；`ssd-rw` 同时允许写。开放写
之前先备份分区镜像，试错之后可以原样写回。监听者数量上限为 16。

`prngclk` 返回时钟使能结果、频率、PRNG 状态寄存器与 `clk_summary` 片段，用来
判定 TZ 的 CE1 随机数是否只差这颗时钟。2026-12-17 实测 `0x20e`/`0x706` 的两次
32 字节 PRNG 与 `0x1001` 的 8/32 字节 PRNG 都成功，`0x108` 的 `-49` 出在
`0x5fb8` 前置步骤。`tzlog` 读到的缓冲一直是全零，在
`CONFIG_QCOM_TZMEM_MODE_SHMBRIDGE=y` 内核上确认共享内存桥启用后仍全零；`0x146bf720`
是 IMEM 中存放诊断区物理地址的指针槽，本机读到 `0x14695000`，把
`qcom_qseecom_dev.tz_diag_phys` 设为该值并映射 0x3000 字节可读出 `adzt` 表头与空环形
日志；旧 `tzdiag` 直接把 `0x146bf720` 当诊断区映射 0x3000 字节，会越过 IMEM 窗口挂起
整机，因此脚本保留 `tzlog`。`mmio` 的读没有保护，访问没有 slave 的地址会让整机
挂起，只能断电恢复。

## sweep 的命中行为

`sweep` 按版本表与补丁表做笛卡尔积，逐条发送 `0x116` 配置。状态 `-38` 的组
略过，其余结果写入日志；日志最多逐条列出 20 组非命中结果，命中组总是列出。
状态 0 表示命中，探针记下版本号与补丁级别并立即停止网格，当前版本行尚未发送的
补丁与后续版本都不再发送。

命中之后，后续 `probe` 行里的 `?v` 与 `?p` 会替换成命中的版本号与补丁级别；
没有命中时这两项按 0 发出。失败的配置会把 TA 的已初始化标志清 0，之后所有命令
返回 `-1000`，因此网格扫完的那一轮结果只看 `sweep` 自己的记录。

## 主机侧校验

`--dry-run` 只解析脚本并输出将要发送的内容，不打开设备、不访问物理地址：

```bash
qemu-aarch64 <BUILD_DIR>/qtee-smoke --dry-run --script <脚本>
```
