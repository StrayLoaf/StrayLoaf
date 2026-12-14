# vendor/displayquality-se

DBY-W09 在 OneUI 8 GSI（Android 16）上的 display quality 桩。只服务三星的 system：
配方 `dby-w09/gsi-oneui8` 的 `displayquality` 单元引用本目录，`aosp16` 与
`gsi-hyperos4` 没有这个服务。

## 接口与行为

| 项 | 值 |
|:--|:--|
| 接口 | `vendor.samsung.hardware.displayquality.ISehDisplayQuality` |
| 实例 | `default` |
| 业务事务 | 1 `setOutdoorVisibilityEnhancerEnabled` |
| 版本与哈希查询 | 16777215 `getInterfaceVersion`、16777214 `getInterfaceHash` |
| 返回码 | 0 关闭、1 开启、2 失败、3 不支持 |

Samsung 的 framework 在 `ActivityManagerService.systemReady()` 里构造
`SemDisplayQualityManagerService`，其构造函数经由 `SemDisplayQualityAidlClient` 在
system_server 的 main 线程上调用 `ServiceManager.waitForService()` 取这个实例。唯一的
业务事务是户外可见性增强；本机面板没有三星的 LTM/SVI 通路，这笔调用一律回 3，框架只
记录返回值，启动流程照常继续。

`getInterfaceVersion()` 回 1，与 AIDL 生成的服务端写死的版本一致；`getInterfaceHash()`
回「无异常」加一个空串，OneUI 的 jar 被 R8 裁掉了接口哈希常量，系统里没有调用方。

## 缺席时的后果

`waitForService()` 没有超时。服务缺席时 system_server 的 main 线程停在等待上，
Watchdog 每 68 秒以 `Blocked in handler on main thread (main)` 终止一次 system_server，
zygote 随后重启并重复这一轮。这条路径没有开关可关：`HAL_SUPPORT` 与 `LTM_SUPPORT`
是 R8 折叠进 framework.jar 的常量，只要构造函数执行就一定会取服务。

服务因此以 `class hal` 常驻，由 `shared/vendor/displayquality.rc` 拉起，先于
system_server 的 `systemReady()` 注册。改用 lazy 会让拉起与注册的往返发生在 main 线程
阻塞期间，常驻可以保证查找时已经在册。

## 实现方式

服务端是手写的 `AIBinder` 类，只用 `libbinder_ndk` 的 C 接口，没有 AIDL 生成的模块。
事务号与返回码来自 `services.jar` 里 `ISehDisplayQuality$Stub$Proxy` 与
`SemDisplayQualityAidlClient` 的反编译结果，常量与逐分支的说明见 `main.cpp`。

## 文件

| 文件 | 内容 |
|:--|:--|
| `main.cpp` | `AIBinder` 服务端与三个事务 |
| `Android.bp` | 模块 `android.hardware.displayquality.seh-service`，`vendor: true` |

更新时间：2026-12-13 08:53 +08:00
