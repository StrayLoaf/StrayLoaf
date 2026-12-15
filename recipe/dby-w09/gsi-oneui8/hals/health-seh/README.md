# vendor/health-seh

更新时间：2026-12-15 10:27 +08:00

DBY-W09 在 OneUI 8 GSI（Android 16）上的 health HAL 扩展。`IHealth/default` 仍由 AOSP 的
libhealth 实现，本目录在其 binder 上附加一个 Samsung 私有的 `ISehHealth` 扩展。这个扩展
只服务三星的 system：配方 `dby-w09/gsi-oneui8` 的 `health` 单元引用本目录；`aosp16` 与
`gsi-hyperos4` 的健康 HAL 是另一份自编实现，见
[`../../../aosp16/shared/hals/health/README.md`](../../../aosp16/shared/hals/health/README.md)。

## 接口与行为

| 项 | 值 |
|:--|:--|
| 扩展接口 | `vendor.samsung.hardware.health.ISehHealth` |
| 实例 | `default`，通过 `IHealth/default` 的 `IBinder.getExtension()` 获取 |
| 回调接口 | `vendor.samsung.hardware.health.ISehHealthInfoCallback`，框架侧是 `HealthRegCallbackAidl` |
| 事务 | 1 `registerCallback`、2 `unregisterCallback`、3 `update`、4 `sehWriteEnableToParam` |
| 回调事务 | 1 `update`，入参是 Samsung 私有的 `SehHealthInfo` |

Samsung 的 `BatteryService` 读取 `ISehHealth` 的回调方向。`registerCallback` 登记之后，
HAL 立即上报一份 `SehHealthInfo`；此后的每份新的 `HealthInfo` 与每次 `update` 事务也各上报
一份。四个事务的回包统一是一个 int32 0，对应 Java 侧 `Parcel.readException()` 读取到的
「无异常」。

## SehHealthInfo 的布局

外层依次是三个字段：`readTypedObject` 的存在位 int32（写 1）、`SehHealthInfo` 的长度前缀
int32（从长度字段自身起算）、`aospHealthInfo` 的存在位 int32（写 1）。随后是 VINTF 稳定的
`android.hardware.health.HealthInfo` 与十个三星扩展字段。本机没有对应的三星节点，扩展字段
写 0，`batteryOnline` 按四个 AOSP 充电在线位执行按位或。字段顺序与回填方式见 `main.cpp`
的 `pushSehHealthInfo()`。

## 缺席时的后果

没有扩展时 `IBinder.getExtension()` 返回空，Samsung 的
`HealthRegCallbackAidl.onRegistration()` 直接解引用，system_server 抛出
`NullPointerException`，进程以 `FATAL EXCEPTION IN SYSTEM PROCESS` 终止并重启。displayquality
的缺席同样让启动失败，但那条路径经由 68 秒 Watchdog 超时；这一支在启动流程中立即抛出空指针
异常。

补上扩展但未上报 `SehHealthInfo` 时，`BatteryService.onStart` 能通过，`mHealthInfo` 一直为
空，`JobSchedulerService` 构造里读取 `batteryLevel` 又抛出一次空指针异常。因此服务端两个
方向都要做：回包与主动上报。两处栈与逐帧的排查记录见 `main.cpp` 的文件头。

## 实现方式

服务端是手写的 `AIBinder` 类，没有使用 AIDL 生成的服务端：生成的 `onTransact` 用
`AParcel_readData` 读取入参，框架传入的回调 binder 标记为 VINTF 稳定，读取在实测里以
`BAD_TYPE` 失败；手写版本按字节读取入参。`IHealth` 与扩展的 `AIBinder` 都留在文件作用域，
`BnCInterface::asBinder()` 只把上一次的对象放在 weak 引用里，强引用断开就新建一个对象，
扩展会附加在尚未经过 parcel 传递的对象上。`aidl/` 下的 `ISehHealth.aidl` 只作文档，把反编译
得到的事务号与参数固定下来，未编进产物。

## 构建依赖

| 依赖 | 用途 |
|:--|:--|
| `libhealth_aidl_impl_user` defaults | 上游 health HAL 的编译选项与头文件路径 |
| `libhealth_aidl_impl`（静态库） | `Health`、`HalHealthLoop` 与充电 UI 的实现 |
| `libbase`、`liblog`、`libutils` | 日志与通用工具 |
| `libbinder_ndk` | `IHealth` 注册与手写 `AIBinder` 的 C 接口 |

## 安装与接线

| 项 | 取值 | 出处 |
|:--|:--|:--|
| 模块 | `android.hardware.health-service.seh`，`vendor: true` | `Android.bp` |
| 安装路径 | `/vendor/bin/hw/android.hardware.health-service.example` | 配方 `dby-w09/gsi-oneui8` 的 `health` 单元 |
| 产物根 | `health-root`（`@artifacts/health`） | 同上 |
| exec 类型 | `hal_health_default_exec`，与 `.example` 的路径规则对应 | [`../../shared/selinux/vendor_file_contexts`](../../shared/selinux/vendor_file_contexts) |
| 清单 | 覆盖版可执行文件取 `health-root`；storage 服务、两份 rc、两份 VINTF 片段、两份 AIDL 库与 `libpng.so` 取 `hal-root` | [`../../shared/lists/health-seh.list`](../../shared/lists/health-seh.list) |

配方按上游 example 的路径安装覆盖版，上游 rc
`android.hardware.health-service.example.rc` 与 VINTF 片段
`android.hardware.health-service.example.xml` 由清单从模拟器 vendor 分区的导入根
`hal-root` 带进镜像，服务名仍是 `vendor.health-default`。存储支的
`android.hardware.health.storage-service.default`、对应 rc 与 VINTF 片段同样由
`hal-root` 提供，exec 类型 `hal_health_storage_default_exec` 在
`vendor_file_contexts` 中按 `.default` 路径登记。

`vendor_sepolicy.cil` 保留 `hal_health_default` 与 `hal_health_storage_default` 两个域及
init 过渡规则；参考实现 rc 里的 `file /dev/kmsg w` 与平台策略对 `hal_health_server` 的
写许可共同提供 kmsg 日志通路。
