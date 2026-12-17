# vendor/usb-hal

更新时间：2026-12-16 17:32 +08:00

DBY-W09 上两个 USB HAL 的源码：端口 HAL（`android.hardware.usb-service.dby`）与
gadget HAL（`android.hardware.usb.gadget-service.dby`）。两者分成独立进程，分别由
`shared/vendor/usb-port.rc` 与 `shared/vendor/usb-gadget-hal.rc` 拉起，VINTF 片段在
`shared/vendor/vintf/android.hardware.usb.xml` 与 `android.hardware.usb.gadget.xml`。

本文件说明接口与实现约束。

## 接口与版本

| 服务 | 接口 | 版本 | AIDL 库 | 实现 |
|:--|:--|:--|:--|:--|
| 端口 HAL | `IUsb/default` | V3 | `android.hardware.usb-V3-ndk` | `UsbPorts.cpp` |
| gadget HAL | `IUsbGadget/default` | V1 | `android.hardware.usb.gadget-V1-ndk` | `UsbGadget.cpp` |

两个模块都按 `gnu++20` 编译，统一启用 `-Wall -Wextra -Werror`。端口 HAL 的请求在
端口名或事务号未知时回报 `EX_ILLEGAL_ARGUMENT`；角色切换、数据使能、污染物检测
与功率限制回报 `EX_UNSUPPORTED_OPERATION`，并把 `Status::NOT_SUPPORTED` 经回调告知
框架。`resetUsbPort()` 的返回方式单独处理：合法请求经回调报告 `Status::NOT_SUPPORTED`，
AIDL 调用本身返回 `ScopedAStatus::ok()`。

gadget HAL 的 `setCurrentUsbFunctions()` 总是返回成功，装配结果通过回调的
`Status` 交付；回调自身失败只记录日志。

## 端口 HAL 固定上报一个 UFP/sink 端口

本机没有可观测的 Type-C 端口：dwc3 的设备树 `dr_mode` 是 `peripheral`，板级设备树
没有启用 PM8150B 的 Type-C 区，内核也没有注册 `/sys/class/usb_role` 端口。框架的
`UsbPortManager` 在没有任何端口时把 Settings 的 USB 偏好设置页全部灰显，因此实现
上报一个固定的 `port0`：`currentDataRole=DEVICE`、`currentPowerRole=SINK`、
`currentMode=UFP`，三个 `canChange*` 均为 false，`supportedModes` 只有 `UFP`。

`currentMode` 非 `NONE` 让框架把端口判定为已连接，Settings 因此允许切换 USB 用途。
没有 CC 引脚与 PD 协议栈，污染物检测、功率限制、合规告警与 alt mode 都按缺失能力
回报，插头方向返回 `UNKNOWN`。事务号只使用非负值，本实现不保存事务状态；负值按
参数错误拒绝。

## gadget HAL 与属性触发器

`init.usb.configfs.rc` 的做法是给每种组合写一段属性触发器，固定链接函数目录并写
UDC，新增组合就要新增动作。本实现看到 VINTF 里的 `IUsbGadget/default` 后，框架
改用 `UsbHandlerHal` 分支，把功能组合以 `GadgetFunction` 位图交给服务：服务清空
旧组合、按位图链接函数、等待 FunctionFS 端点、写入 UDC 完成绑定。`sys.usb.config`
系列属性退出装配流程，adbd 由 system_server 的 `AdbService` 与开机阶段的 usbd 负责
启动与停止。

configfs 骨架、函数实例与 FunctionFS 挂载仍由 `shared/vendor/usb-gadget.rc` 在
`on fs` 建好，gadget HAL 省略目录创建。写入统一经由 `writeConfigfs()`：`unique_fd`
管理描述符，`TEMP_FAILURE_RETRY` 吸收信号中断，`errno` 保留到描述符关闭之后。

## 支持的组合与 VID/PID

VID 固定为 `0x18D1`。PID、配置字符串与 MS OS 描述符开关沿用 AOSP 设备树与 Pixel
gadget HAL 的数值，Windows 的 MTP 与 ADB 驱动按这组数值识别用途。`RNDIS|NCM`
双网络组合在 AOSP 中没有分配 PID，本机取 `0x4EEF`（不带 ADB）与 `0x4EF0`（带 ADB）。

| 功能组合 | PID | 配置字符串 | OS 描述符 |
|:--|:--|:--|:--|
| ADB | `0x4EE7` | `adb` | 开 |
| MTP | `0x4EE1` | `mtp` | 开 |
| MTP + ADB | `0x4EE2` | `mtp_adb` | 开 |
| PTP | `0x4EE5` | `ptp` | 开 |
| PTP + ADB | `0x4EE6` | `ptp_adb` | 开 |
| MIDI | `0x4EE8` | `midi` | 关 |
| MIDI + ADB | `0x4EE9` | `midi_adb` | 开 |
| RNDIS | `0x4EE3` | `rndis` | 关 |
| RNDIS + ADB | `0x4EE4` | `rndis_adb` | 开 |
| NCM | `0x4EEB` | `ncm` | 关 |
| NCM + ADB | `0x4EEC` | `ncm_adb` | 开 |
| RNDIS + NCM | `0x4EEF` | `rndis_ncm` | 关 |
| RNDIS + NCM + ADB | `0x4EF0` | `rndis_ncm_adb` | 开 |
| Accessory | `0x2D00` | `accessory` | 关 |
| Accessory + ADB | `0x2D01` | `accessory_adb` | 开 |
| UVC | `0x4EED` | `uvc` | 关 |
| UVC + ADB | `0x4EEE` | `uvc_adb` | 开 |

MTP、PTP 与 ADB 经由 FunctionFS 实现，实例分别是 `ffs.mtp`、`ffs.ptp`、`ffs.adb`，
描述符由 MtpServer 与 adbd 写入；MIDI、RNDIS、NCM、Accessory 与 UVC 是内核函数，实例
`midi.gs5`、`rndis.gs4`、`ncm.gs6`、`accessory.gs2` 与 `uvc.gs7` 链接后即可绑定。
UVC 的格式与头部链接由 `usb-gadget.rc` 预先建在 configfs 中，框架侧入口由
`/vendor/build.prop` 的 `ro.usb.uvc.enabled=true` 打开。MIDI、RNDIS、NCM、UVC 与
Accessory 单独出现时 OS 描述符保持关闭，带 ADB 的组合打开；打开只让主机多解析一段 BOS。

AUDIO_SOURCE 位在 AIDL 中有定义，ACK 6.18 没有 `f_audio_source` 内核函数，HAL 的函数表
与组合表不包含这一位，请求包含该位的组合回报 `Status::CONFIGURATION_NOT_SUPPORTED`。
位图不在上表之内时，服务同样回报 `Status::CONFIGURATION_NOT_SUPPORTED`。

`usb-gadget.rc` 还创建其余内核函数的实例，供手工 configfs 使用：`acm.gs8`、`gser.gs9`、
`obex.gs10`、`ecm.gs11`、`geth.gs12`（ECM subset）、`eem.gs13`、`phonet.gs14`、
`mass_storage.gs15`、`uac1.gs16`、`uac1_legacy.gs17`、`uac2.gs18`、`midi2.gs19`、
`hid.gs20`、`printer.gs21`、`tcm.gs22`、`Loopback.gs23` 与 `SourceSink.gs24`。这些函数
没有 GadgetFunction 位，由用户态按需设置属性并链接。legacy precomposed `g_*` 驱动不在
内核中开启；USB3 链路与 Type-C 角色切换受设备树限制，保持现状。

## SELinux 域

`shared/selinux/vendor_sepolicy.cil` 声明两个自建域，`vendor_file_contexts` 登记
可执行文件类型；服务名的标签沿用平台 `plat_service_contexts` 的映射。

| 服务 | 域 | exec 类型 | 进程身份 |
|:--|:--|:--|:--|
| 端口 HAL | `hal_usb_default` | `hal_usb_default_exec` | `system:system` |
| gadget HAL | `hal_usb_gadget_default` | `hal_usb_gadget_default_exec` | `root:root` |

gadget 域额外获得 `/sys/class/udc` 的读许可（`sysfs_udc` 的目录、文件与链接）、
自身的 `dac_override` 与 `dac_read_search`，以及 `ffs_control_prop` 的写许可：
`/dev/usb-ffs/adb` 由 `on fs` 建成 `0770 shell:shell`，`access(R_OK)` 探测端点时需要
前两条 capability；切换含 ADB 的组合时要写 `sys.usb.ffs.ready` 与 adbd 握手，写属性
还需要 `property_socket` 与到 `init` 的 `unix_stream_socket connectto` 许可。平台的
`hal_usb` 与 `hal_usb_gadget` 属性已经覆盖 configfs、functionfs 与 binder 注册，
vendor 侧只补充域、exec 类型与上述缺口。

## 失败模式

- **UDC 未出现**：dwc3 的 probe 晚于两个服务启动，`findUdc()` 在调用方给出的预算内
  轮询 `/sys/class/udc`，超时后回调 `Status::ERROR`。目录由 `std::filesystem` 的
  `error_code` 接口枚举，目录缺失时记录错误码并继续等待。
- **FunctionFS 端点未就位与 adbd 重写描述符**：`ffs.mtp`、`ffs.ptp`、`ffs.adb` 的
  `epN` 需要等待用户态进程写入描述符后出现。`endpointsReady()` 每 50 ms 用
  `access(R_OK)` 探测一次，超时即放弃绑定。`ffs.mtp` 与 `ffs.ptp` 的挂载带
  `no_disconnect=1`，解绑后保留描述符；`ffs.adb` 没有该参数，adbd 关闭 `ep0` 时
  `ffs_closed()` 会调用 `unregister_gadget_item()` 把整个 gadget 从 UDC 上摘掉。
  装配含 ADB 的组合时，服务先把 `sys.usb.ffs.ready` 清 0 再拆绑，等 adbd 重新打开
  `ep0`、写出描述符并置 1，同时核对 configfs 的 `ready` 属性与 `epN` 后再链接
  `ffs.adb` 并写 UDC，避免刚绑定就被 `ffs_closed()` 摘掉。
- **休眠唤醒或主机复位后的 UDC 摘除**：dwc3 的 `composite_disconnect` 会让 ffs 收到
  disable，adbd 关闭并重开 `ep0` 时同样通过 `ffs_closed()` 把 UDC 摘空；HAL 记录的
  `mApplied` 仍是真。监视线程每 100 ms 读一次 `UDC` 与各 ffs 实例的 `ready` 属性，
  发现 UDC 为空且新描述符与端点都已就绪时把 UDC 写回，主机因此可以重新枚举。
- **写 UDC 得到 EBUSY**：解绑是异步完成的，紧接着的绑定偶尔返回 `EBUSY`，控制器
  复位阶段会得到 `ENODEV`。`writeUdc()` 对这两种错误重试 20 次、间隔 60 ms，并共用
  本次装配的截止时间；其他错误立即终止。
- **组合装配失败**：`applyFunctions()` 失败时，服务把上一个成功组合重新装配。
  首次装配只使用总预算减去 1200 ms 恢复预留的时间，恢复调用可以使用余下的预算；
  恢复成功时把回调状态改成 `Status::SUCCESS`，避免框架把组合设为 `NONE` 后拆掉
  刚恢复的绑定；恢复失败时 USB 停在拆下状态，设备从主机侧消失。
- **回调失败**：两个服务的回调返回值只记录日志，保持自身的返回状态；框架侧按
  `Status` 与下一次查询继续推进。

## 文件

| 文件 | 内容 |
|:--|:--|
| `UsbPorts.h`、`UsbPorts.cpp` | 端口 HAL 的声明与实现 |
| `main.cpp` | 端口 HAL 的服务注册入口 |
| `UsbGadget.h`、`UsbGadget.cpp` | gadget HAL 的声明与实现 |
| `gadget_main.cpp` | gadget HAL 的服务注册入口 |
| `Android.bp` | 两个 `cc_binary` 的构建声明 |
| `README.md` | 本文件 |
