# vendor/health-seh

DBY-W09 在 OneUI 8 GSI（Android 16）上的 health HAL 扩展。`IHealth/default` 仍由 AOSP
的 libhealth 实现，本目录在其 binder 上挂一个 Samsung 私有的 `ISehHealth` 扩展。只服务
三星的 system：配方 `dby-w09/gsi-oneui8` 的 `health` 单元引用本目录，`aosp16` 与
`gsi-hyperos4` 用模拟器镜像的参考实现。

## 接口与行为

| 项 | 值 |
|:--|:--|
| 扩展接口 | `vendor.samsung.hardware.health.ISehHealth` |
| 实例 | `default`，通过 `IHealth/default` 的 `IBinder.getExtension()` 取得 |
| 回调接口 | `vendor.samsung.hardware.health.ISehHealthInfoCallback`，框架的 `HealthRegCallbackAidl` |
| 事务 | 1 `registerCallback`、2 `unregisterCallback`、3 `update`、4 `sehWriteEnableToParam` |
| 回调事务 | 1 `update`，入参是 Samsung 私有的 `SehHealthInfo` |

Samsung 的 `BatteryService` 读 `ISehHealth` 的回调方向。`registerCallback` 登记之后，
HAL 立即上报一份 `SehHealthInfo`；此后的每份新的 `HealthInfo` 与每次 `update` 事务也
各上报一份。四个事务的回包统一是一个 int32 0，对应 Java 侧 `Parcel.readException()`
读到的「无异常」。

`SehHealthInfo` 的外层是 Java parcelable 共有的长度前缀，第一个字段是 VINTF 稳定的
`android.hardware.health.HealthInfo`，其后十个是三星的扩展字段。本机没有对应的三星
节点，扩展字段写 0，`batteryOnline` 取四个 AOSP 充电在线位的或。字段顺序与布局见
`main.cpp` 的 `pushSehHealthInfo()`。

## 缺席时的后果

没有扩展时 `IBinder.getExtension()` 返回空，Samsung 的
`HealthRegCallbackAidl.onRegistration()` 直接解引用，system_server 抛
`NullPointerException`，进程以 `FATAL EXCEPTION IN SYSTEM PROCESS` 终止并重启。与
displayquality 的 68 秒 Watchdog 超时不同，这一支在启动路径上当场抛出空指针。

补上扩展但不上报 `SehHealthInfo` 时，`BatteryService.onStart` 能通过，`mHealthInfo`
一直为空，`JobSchedulerService` 构造里读 `batteryLevel` 又抛一次空指针。因此服务端
两个方向都要做：回包与主动上报。

## 实现方式

服务端是手写的 `AIBinder` 类，没有用 AIDL 生成的服务端。生成的 `onTransact` 用
`AParcel_readData` 读入参，框架传来的回调 binder 标了 VINTF 稳定，读入在实测里以
`BAD_TYPE` 失败；手写版本按字节读入参，只依赖 `libbinder_ndk` 的 C 接口。

`IHealth` 与扩展的 `AIBinder` 都留在文件作用域：`BnCInterface::asBinder()` 把上一次的
对象放在 weak 引用里，强引用断了就新建一个，扩展会挂在一个没被 parcel 过的对象上。
`aidl/` 下的 `ISehHealth.aidl` 只作文档，把反编译得到的事务号与参数固定下来，未编进
产物。

## 文件

| 文件 | 内容 |
|:--|:--|
| `main.cpp` | `SehHealth` 子类、手写的 `AIBinder` 服务端、`SehHealthInfo` 的 Parcel 布局 |
| `Android.bp` | 模块 `android.hardware.health-service.seh`，`vendor: true` |
| `aidl/vendor/samsung/hardware/health/ISehHealth.aidl` | 接口形状，只作文档 |

产物由配方落到 `bin/hw/android.hardware.health-service.example`，占用上游 example 的
rc 与 VINTF 片段所指向的路径。

更新时间：2026-12-13 08:53 +08:00
