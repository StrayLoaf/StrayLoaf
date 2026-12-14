# vendor/qtee

`/dev/qseecom` 的最小客户端库与原始请求探针。协议判据与实施进度见
`DevDocs/aoloa/tee-access.md`。

| 文件 | 内容 |
|:--|:--|
| `include/qseecom_client.h` | 客户端接口：lookup、send、监听者注册/收/答 |
| `client.c` | 上面七个 ioctl 的封装 |
| `devnode.c` | 首阶段自建 `/dev`：内核未启用 `CONFIG_DEVTMPFS`，挂载 tmpfs 后按 sysfs 类目录 mknod 出 `kmsg`、`qseecom`、`sda1` |
| `modprobe.c` | 首阶段自行装载模块：按 `modules.load` 请求清单与 `modules.dep` 依赖顺序调用 `finit_module` |
| `smoke.c` | `qtee-smoke`：按探测脚本发送原始请求，监听者线程按需应答，另有 `tzlog`/`tzdiag` 两处 TZ 侧读取、`prngclk` 时钟探测、`clk` 只读时钟框架、`mmio` 直接读写物理地址与 `wait` 延时 |
| `Makefile` | 交叉编译成静态 aarch64，产物由 `scripts/build-vendor.sh` 收走 |

## 用途

`qtee-smoke` 只做三件事：把十六进制命令字原样交给 TA、把应答
开头几个字节写进日志、在 TA 请求安全存储服务时把请求内容打印出来。这样在实现 HAL 之前
就能确认命令字、参数表布局，以及 `ssd` / `rpmb` 监听者是否被触发。

## 运行方式

首阶段把它当 PID 1 直接运行，不经过 init、`system` 与 SELinux：

```
just vendor
just pack
just boot-fit --extra rdinit=/qtee-smoke
just tee-smoke --fetch
```

脚本末行写 `action reboot` 时，探针收尾会调用 `reboot(RB_AUTOBOOT)` 经 PSCI 复位，
设备自行回到 U-Boot fastboot；之后 `fastboot reboot-bootloader`
→ `fastboot oem edl` → `just fetch-log` 即可取回日志。从 ABL fastboot 回 U-Boot
用 `fastboot reboot recovery`，省掉一次 EDL 往返。

探测脚本是 `configs/<线名>/qtee-cmds.txt`，随 ramdisk 写到 `/qtee-cmds.txt`。
修改命令只需编辑脚本并重新打包 FIT。

作为 PID 1 运行时，探针会先完成两件 init 本该完成的事：把 tmpfs 挂载到 `/dev` 并按 sysfs
创建 `kmsg`、`qseecom`、`sda1` 节点（内核未启用 `CONFIG_DEVTMPFS`），再把模块装载放到后台线程
（UFS 与它的 QMP PHY 都是模块，模块未装载时块设备不会出现，`rawdump_log` 也就没有可写的分区）。
探针不是 PID 1 时跳过这两步。

探测脚本里两种发送请求的写法：`probe <名字> <十六进制字...>` 按 32 位小端字发出，`raw <名字> <十六进制字节串>` 按字节发出，后者用于 CBOR 之类长度不是 4 的倍数的报文。

另外几条辅助指令：`wait <秒>` 延后后面的请求，`tzlog` 读回用 SCM 登记给 QSEE OS 的 qsee_log 缓冲，`tzdiag` 读取 TZBSP 诊断区，`prngclk on|off|status` 让 HLOS 持有或放开 PRNG 的 AHB 时钟，`clk` 只打印一遍 `clk_summary` 里 prng/ce 相关行而不获取时钟句柄（两者对照可分清 consumer 列那一行是否由探针自行创建），`mmio read|write|or|and <地址> [值]` 经 `/dev/mem` 直接访问物理地址，`ls <目录> [筛选词]` 与 `link <路径>` 查看设备与驱动的绑定。`tzlog` 与 `tzdiag` 两处都是空的：`tzlog` 一直是全零，`tzdiag` 读取一次就会挂起整台设备，因此脚本里只保留 `tzlog`，`TZDIAG` 在内核侧默认关闭。`prngclk` 返回时钟使能结果、频率、PRNG 状态寄存器与 `clk_summary` 里 prng/ce 相关行，用于判定 TZ 的 CE1 随机数是否只差这颗时钟。`mmio` 的读没有保护：探测 `0x153024` 这种没有 slave 的地址会让整机挂起，只能断电。

另有一个 `sweep <版本表> : <补丁表>`：按网格逐条发送 `0x116` 配置，只把非 `-38` 的结果写进日志，命中后即停止。命中之后，后续 `probe` 行里的 `?v` 与 `?p` 会替换成命中的
版本号与补丁级别。失败的配置会把 TA 的已初始化标志清 0，之后所有命令都返回
`-1000`，网格扫完的那一轮结果因此只看 `sweep` 自己的记录。

主机上校验脚本而不启动设备：

```
qemu-aarch64 out/android17-6.18/vendor/root/qtee-smoke \
    --dry-run --script configs/android17-6.18/qtee-cmds.txt
```
