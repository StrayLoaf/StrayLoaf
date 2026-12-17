# vendor/sensors HAL（SSC 客户端）

更新时间：2026-12-17 18:12 +08:00

DBY-W09 的四路传感器都位于 SDSP（主线里的 SLPI，`0x5c00000`）的 SSC 上。采样与
融合在固件内完成，HAL 只把 SSC 客户端收到的测量值改写进框架的 Event FMQ。本目录
因此由两部分组成：与固件对话的 C 客户端（`src/`、`proto/`），以及实现
`android.hardware.sensors.ISensors/default` 的 AIDL 服务（`hal/`）。

## 协议栈分层

QRTR 到测量值一共三层，每层各占一个源文件：

- **QRTR**（`src/ssc_qrtr.c`）：`AF_QIPCRTR` 的 `SOCK_DGRAM`。名字服务在
  `QRTR_PORT_CTRL`，`NEW_LOOKUP` 提问、`NEW_SERVER` 列出匹配服务并以零地址结束列表，
  SSC 的服务号 `0x190`、instance `0`。零地址终点之前没有匹配项表示服务缺席，此时返回
  `ENOENT`。查找订阅在 socket 存续期间保持，服务消失或重新出现时名字服务推送
  `DEL_SERVER` 与 `NEW_SERVER`；查找结果只对本次连接有效，这些通知到达即向会话层报告
  `-ENOTCONN`。
- **QMI**（`src/ssc_qmi.c`）：只作运输层。控制请求 `0x0020` 携带 protobuf，两条
  指示 `0x0021`、`0x0022` 承载应答与测量值。TLV 布局与 libqmi 的
  `qmi-service-ssc.json` 一致，data 是带 16 位内层长度的数组 TLV。
- **protobuf**（`proto/`）：信封与传感器报文的字段定义来自 libssc
  （`GPL-3.0-or-later`）。UID 是 128 位，拆成 `low`、`high` 两个 `fixed64`。

`src/ssc.c` 在三层之上给出会话接口：`ssc_discover()` 发送 SUID 请求询问某个数据
类型的 uid，`ssc_query()` 再读取属性，`ssc_enable()`、`ssc_disable()` 启停上报，
`ssc_wait_event()` 把测量值排进队列交给 HAL，SSC 服务消失或重新出现时返回
`-ENOTCONN`。消息号由固件固定：SUID 请求
512、应答 768，属性请求 1、应答 128，连续上报 513、变化上报 514，停上报 10，
测量值 1025。

## hexagonrpcd 的角色

SDSP 固件启动时经 FastRPC 反向隧道向 AP 索取传感器配置与注册表，并在校准数据
变化后写回。这条隧道的 AP 端就是 `hexagonrpcd`：它打开 `/dev/fastrpc-sdsp`，把
固件请求的文件名映射到 vendor 与 persist 两棵树，同时实现固件调用的
`sns_registry` 本地接口。上游 `linux-msm/hexagonrpc` 只提供只读的文件服务，本仓库
在 `tools/upstream/hexagonrpc/` 里附带八个补丁（写路径、注册表父目录映射、
`sns_registry` 的 `get_property` 等）。

配方 `sensors` 单元用 `files` 从 `out/hexagonrpcd-prebuilt/hexagonrpcd` 引入
可执行文件，配方内没有对应的构建单元。该路径由树外按
[`tools/upstream/hexagonrpc/README.md`](../../../../../../tools/upstream/hexagonrpc/README.md)
的流程交叉编译产生：获取上游源码、应用八个补丁、用 meson 与
`aarch64-linux-gnu-gcc` 编译，再把 `hexagonrpcd/hexagonrpcd` 放到这个位置。
需要目标内核的 `misc/fastrpc.h`，头文件从内核源码导出。

固件看到的目录（基准是 `/vendor/etc/hexagonrpc/dby-w09/sensors/`）：

| 相对路径 | 内容 |
|:--|:--|
| `config/*.json` | 每个传感器的配置文件，来自原厂 vendor 分区 |
| `sns_reg.conf` | 注册表模板 |
| `persist` | 符号链接到 `/mnt/vendor/persist/sensors/registry`，固件写回的运行期数据落在这里 |

## 四个传感器

| SSC 数据类型 | AIDL 类型 | 型号 | 配置最高速率 | 上报方式 |
|:--|:--|:--|:--|:--|
| `accel` | `ACCELEROMETER` | TDK-Invensense t1000 | 800 Hz | 连续 |
| `gyro` | `GYROSCOPE` | TDK-Invensense t1000 | 800 Hz | 连续 |
| `mag` | `MAGNETIC_FIELD` | memsic mmc56x3x | 100 Hz | 连续 |
| `ambient_light` | `LIGHT` | ams als_s001_002 | 按变化 | 变化上报（`ON_CHANGE`） |

型号来自 SSC 上登记的 `name` 与 `vendor` 属性。环境光在 `hal/Sensors.cpp` 的
`kSpecs` 里写 `als_s001_002`，`../../dts/sm8250-huawei-dby-w09.dts` 的注释却写
TCS3408；缺少原厂 `sns_reg` 条目或实机 I2C 型号证据，这项型号待确认。量程、分辨率
这类描述写在 `kSpecs` 表里。

采样参数：`kSpecs` 给加速度计与陀螺仪的 `minDelayUs` 为 1250（800 Hz），磁力计为
10000（100 Hz），三者的 `maxDelayUs` 都是 1 000 000。`batch()` 按每个传感器自身的
`minDelayUs` 与 `maxDelayUs` 限制周期，`samplingPeriodNs` 为 0 时取 `minDelayUs`
对应的最快档位，磁力计因此最高为 100 Hz。环境光属于变化上报（`stream_type` 非零），
`batch()` 保留其变化上报方式并忽略周期参数。

`kSpecs` 里的 `fifoMax` 全部为 0，`fifoReserved` 也是 0，框架在
`SensorInfo::fifoMaxEventCount` 中看到 0，因此按无批处理方式请求。HAL 没有实现
批处理 FIFO，`batch()` 收到非零 `maxReportLatencyNs` 时记录告警并按立即上报处理：
每条测量值直接写入 Event FMQ，实际延迟为 0，满足不超过请求上限的语义。四路都是
普通（非唤醒）传感器，HAL 没有唤醒锁，`flush()` 直接返回一条
`META_DATA_FLUSH_COMPLETE`。

## 与框架的接线

服务名分三层：

| 层 | 名称 |
|:--|:--|
| soong 模块与可执行文件 | `android.hardware.sensors-service.dby-w09` |
| init 服务 | `vendor.sensors-dby-w09` |
| AIDL 实例 | `android.hardware.sensors.ISensors/default` |

可执行文件装在 `/vendor/bin/hw/`，rc 是 `../vendor/sensors.rc`（铺成
`/vendor/etc/init/sensors-dby-w09.rc`）：`class hal`、`user system`、`group system`、
`shutdown critical`。VINTF 片段 `../vendor/vintf/android.hardware.sensors.xml` 声明
`android.hardware.sensors` 的 AIDL 版本 3 与 `ISensors/default`。

Event FMQ 由框架建立，HAL 在 `initialize()` 里按描述符构建 `AidlMessageQueue`
（`resetPointers` 置位），写入方向只有 HAL 一侧。每写一条就用
`EVENT_QUEUE_FLAG_BITS_READ_AND_PROCESS` 唤醒框架线程。wake lock 队列的描述符接收
后丢弃：四路都属于非唤醒传感器，HAL 一侧无需等待唤醒计数。

事件载荷按类型分三种：`vec3`（加速度、陀螺仪、磁力计）、`scalar`（环境光）、`meta`
（flush 完成）。时间戳来自固件上报的 19.2 MHz DSP 计数，首条事件校准到
`CLOCK_BOOTTIME`，此后每 10 秒或偏差超过 1 ms 重校一次。

坐标系：面板以 90 度安装在横屏机身上，固件按面板原生方向给出分量，HAL 把 x、y
换算成 `(-y, x)` 以符合机身自然方向；推导与前提写在 `hal/Sensors.cpp` 的
`panelFrameToDeviceFrame`。

## SELinux 与设备节点

策略在 `../selinux/vendor_sepolicy.cil`，节点标签在 `../selinux/vendor_file_contexts`。

- **HAL 进程**（`hal_sensors_default`）：`qipcrtr_socket` 的创建、绑定、连接、读写与
  收发；`system_server` 的 `fd use`；`system_server_tmpfs` 的 `read`、`write`、
  `getattr`、`map`。Event FMQ 在 system_server 的 memfd 上，缺 `system_server_tmpfs`
  许可时 `initialize()` 在参数解包阶段就被拒，传感器只有 active 而没有数据。
- **HAL 可执行文件**（`hal_sensors_default_exec`）：`init` 的域转换与 `entrypoint`。
- **hexagonrpcd 进程**（`hexagonrpcd`）：`vendor_file` 目录的检索、打开与读取；
  `vendor_configs_file` 的目录检索以及文件读取；`kmsg_device` 的打开与读写；
  `/dev/kmsg_debug` 所在 `tmpfs` 的打开与写；`sysfs` 文件的读取（按 remoteproc 的
  compatible 识别 DSP 名字）；`fastrpc_device` 的打开、读写、`ioctl` 与 `map`；
  `dby_persist_sensors_file` 的目录与文件读写、创建与删除。
- **hexagonrpcd 可执行文件**（`hexagonrpcd_exec`）：`init` 的域转换与 `entrypoint`。
- **`/dev/fastrpc-sdsp`、`/dev/fastrpc-adsp`**（`fastrpc_device`）：属主由
  `../vendor/ueventd.rc` 改成 `system:system 0660`，供以 system 身份运行的
  hexagonrpcd 打开。
- **`/mnt/vendor/persist/sensors(/.*)?`**（`dby_persist_sensors_file`）：原厂盘上的
  标签属于 HarmonyOS，`dby-w09.rc` 在 `on fs` 里 `restorecon_recursive` 重新标记。

`/dev/fastrpc-sdsp` 由内核在模块装载时创建，这个时刻早于 vendor 挂载，ueventd 读取
vendor 的 `file_contexts` 时那份分区还在未挂载状态，节点会停在 `device` 类型。
`dby-w09.rc` 在 vendor 与 persist 挂载完成之后再执行一次 `restorecon`，随后显式
`start vendor.hexagonrpcd-sdsp`，因此 hexagonrpcd 的启动时刻由挂载顺序决定，与
`class` 的排队无关。sensors HAL 属于 `class hal`，在 `post-fs-data` 之后启动。

## 失败模式

- **SDSP 未就绪**：QRTR 上无法定位 `0x190`，`ssc_open()` 报告「QRTR 上找不到 SSC
  服务」。HAL 每秒重试一次、最多 60 次，仍然失败则进程退出；init 按普通服务机制
  重启它。`shutdown critical` 只改变关机阶段的终止行为。60 秒的窗口要覆盖 SLPI
  固件与 hexagonrpcd 的启动时间。
- **SDSP 重启或退出**：QRTR 查找订阅收到名字服务推送的 `DEL_SERVER` 或 `NEW_SERVER`
  后，`ssc_qrtr_recv()` 返回 `-ENOTCONN`，`ssc_wait_event()` 把错误交给 HAL 事件循环。
  HAL 以 `LOG(FATAL)` 退出，由 init 拉起新实例；框架收到 binder 死亡通知后重新连接
  并恢复传感器的启用状态。hexagonrpcd 在 FastRPC 连接断开后同样由 init 重启。
- **`sns_reg` 缺失或为空**：固件因此注册失败，`ssc_query()` 对每种数据类型等待
  2 秒后报告超时或 `ENOENT`；四路都没有结果时 HAL 记录「SSC 上没有任何可用传感器」
  并退出。hexagonrpcd 的 `stdio_to_kmsg` 会把固件申请而缺失的路径写进内核日志。
- **标签或属主缺失**：hexagonrpcd 无法打开 `/dev/fastrpc-sdsp` 或 persist 时以退出码
  4 结束，日志在 `dmesg`；HAL 侧缺 `qipcrtr_socket` 许可时 `socket()` 返回 `EACCES`，
  `ssc_open()` 直接失败。
- **Event FMQ 描述符失效**：`initialize()` 判定 `isValid()` 与 eventflag 字之后返回
  `EX_ILLEGAL_ARGUMENT`，框架侧因此没有任何数据可读。
- **队列满或唤醒失败**：单条测量值丢弃并记录日志，事件循环继续；`flush()` 遇到同样
  情况返回 `ERROR_BAD_VALUE`，向框架表明这次 flush 没有完成。

## 文件

| 文件 | 内容 |
|:--|:--|
| `hal/Sensors.cpp`、`hal/Sensors.h` | AIDL 服务实现；`SscClient` 用 RAII 持有 SSC 通道与上报会话，析构时先停会话再关通道 |
| `hal/main.cpp` | 注册 binder 服务，日志写入 logd |
| `src/ssc.c`、`src/ssc.h` | 会话层：发现、属性、启停、事件队列、报文解码 |
| `src/ssc_qmi.c`、`src/ssc_qmi.h` | QMI 消息的构造与解析 |
| `src/ssc_qrtr.c`、`src/ssc_qrtr.h` | QRTR 的收发、服务发现与重启通知 |
| `src/ssccli.c` | 命令行探针，打印四路属性或订阅一路读数 |
| `proto/*.proto` | 信封与传感器报文，派生自 libssc |
| `third_party/protobuf-c/` | protobuf-c 的运行时源码与头，`BSD-2-Clause` |
| `Android.bp` | soong 模块：`libsscclient`（静态库）与 `android.hardware.sensors-service.dby-w09`（可执行文件） |
| `Makefile` | 用 NDK 交叉编译 `build/ssccli`，以及给 soong 生成 `build/proto/*.pb-c.c` 的 `proto` 目标 |

## 构建

soong 侧由配方的 `sensors` 单元驱动：配方把本目录铺进 AOSP 树的
`device/strayloaf/dby-w09/hals/ssc`，先执行 `make -C {src} proto` 生成 protobuf-c 的
C 源，再把 `build/proto` 复制到阶段的 `proto/`，最后按 `Android.bp` 编译。两个模块
统一开 `-Wall -Wextra -Werror`，`cpp_std` 为 `gnu++20`；C 源按 soong 的默认 C 标准
编译。

`hexagonrpcd` 位于 soong 图与配方构建单元之外：配方只把
`out/hexagonrpcd-prebuilt/hexagonrpcd` 复制到 `bin/hexagonrpcd`，生成方式见上文。

探针在树外单独编译，产物只依赖 bionic。`Makefile` 默认
`NDK=/opt/android-ndk`、`API=36`，编译器使用
`$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android36-clang`；宿主机
需要 `protoc` 与 `protoc-gen-c`。

```bash
make            # 生成 build/ssccli
make proto      # 只生成 build/proto/*.pb-c.c 与 *.pb-c.h
make clean
```
