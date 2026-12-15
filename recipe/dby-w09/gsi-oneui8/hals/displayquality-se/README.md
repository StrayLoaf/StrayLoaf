# vendor/displayquality-se

更新时间：2026-12-15 09:53 +08:00

DBY-W09 在 OneUI 8 GSI（Android 16）上的 display quality 桩。只服务三星的 system：配方
`dby-w09/gsi-oneui8` 的 `displayquality` 单元引用本目录，`aosp16` 与 `gsi-hyperos4` 没有
这个服务。

## 接口与行为

| 项 | 值 |
|:--|:--|
| 接口 | `vendor.samsung.hardware.displayquality.ISehDisplayQuality` |
| 实例 | `default` |
| 业务事务 | 1 `setOutdoorVisibilityEnhancerEnabled` |
| 版本与哈希查询 | 16777215 `getInterfaceVersion`、16777214 `getInterfaceHash` |
| 协议返回码 | 0 关闭、1 开启、2 失败、3 表示未支持；本机的业务事务固定返回 3 |

Samsung 的 framework 在 `ActivityManagerService.systemReady()` 里构造
`SemDisplayQualityManagerService`，其构造函数经由 `SemDisplayQualityAidlClient` 在
system_server 的 main 线程上调用 `ServiceManager.waitForService()` 获取这个实例。唯一的
业务事务是户外可见性增强；本机面板没有三星的 LTM/SVI 通路，该调用统一返回 3，框架只记录
返回值，启动流程照常继续。

`getInterfaceVersion()` 返回 1，与 AIDL 生成的服务端固定的版本一致；`getInterfaceHash()`
返回「无异常」与一个空串，OneUI 的 jar 被 R8 裁掉接口哈希常量，系统里没有调用方。

## 缺席时的后果

`waitForService()` 没有超时。服务缺席时 system_server 的 main 线程停留在等待上，Watchdog
每 68 秒以 `Blocked in handler on main thread (main)` 终止一次 system_server，zygote 随后
重启并重复这一轮。`HAL_SUPPORT` 与 `LTM_SUPPORT` 是 R8 折叠进 framework.jar 的常量，
构造函数执行时必然获取服务，这条路径没有可用的开关。

服务因此以 `class hal` 常驻，先于 system_server 的 `systemReady()` 注册。改用 lazy 会让
启动与注册的往返落在 main 线程阻塞期间，常驻可以保证查找时已经在册。

## 实现方式

服务端是手写的 `AIBinder` 类，事务号与返回码来自 `services.jar` 里
`ISehDisplayQuality$Stub$Proxy` 与 `SemDisplayQualityAidlClient` 的反编译结果。Binder
服务端使用 `libbinder_ndk` 的 C 接口，日志使用 `libbase` 与 `liblog`，没有 AIDL 生成的
模块。常量与逐分支的说明见 `main.cpp`。

## 部署与权限

| 项 | 取值 | 出处 |
|:--|:--|:--|
| 安装路径 | `/vendor/bin/hw/android.hardware.displayquality.seh-service` | 配方 `dby-w09/gsi-oneui8` 的 `displayquality` 单元 |
| rc | `/vendor/etc/init/displayquality-se.rc`；服务名 `vendor.seh-displayquality`，`class hal`，`user system`，`group system` | [`../../shared/vendor/displayquality.rc`](../../shared/vendor/displayquality.rc) |
| 域与 exec 类型 | `hal_samsung_displayquality_default`、`hal_samsung_displayquality_default_exec` | [`../../shared/selinux/vendor_sepolicy.cil`](../../shared/selinux/vendor_sepolicy.cil)、[`../../shared/selinux/vendor_file_contexts`](../../shared/selinux/vendor_file_contexts) |
| 服务名标签 | `hal_samsung_displayquality_service` | [`../../shared/selinux/vendor_service_contexts`](../../shared/selinux/vendor_service_contexts) |
| 构建依赖 | `libbase`、`libbinder_ndk`、`liblog`，无 AIDL 生成模块 | `Android.bp` |

清单条目在 [`../../shared/lists/oneui-hal.list`](../../shared/lists/oneui-hal.list)。
