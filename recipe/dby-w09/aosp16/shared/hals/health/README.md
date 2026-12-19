# vendor/health

更新时间：2026-12-19 15:11 +08:00

DBY-W09 在 Android 16 AOSP GSI 上的健康 HAL。`IHealth/default`（AIDL V4）直接读取
`pm8150b_battery` 导出的 sysfs 节点，取值时机由事件决定：内核的 SPMI 输入中断到达时
立即读取一次并按需推送，另外每 60 秒一份心跳。同一单元编出存储支 `IStorage/default`，
只做 UFS 的手动回收。字段映射与接口约束见本文。

## 与参考实现的差别

| 项 | AOSP 参考实现（`android.hardware.health-service.example`） | 本单元 |
|:--|:--|:--|
| 取值 | `libbatterymonitor` 扫描 `/sys/class/power_supply` 的全部设备 | 只读取 `battery` 与 `usb` 两颗，字段与 `pm8150b_battery` 逐一对应 |
| 采样 | `libhealthloop` 的缺省周期，fast 60 秒、slow 600 秒 | 事件到达时读取，另设 60 秒心跳 |
| 推送 | 每个周期推送一份 | 状态位变化时推送，另外每 60 秒一份心跳 |
| 事件 | uevent（eBPF 过滤）加 timerfd | uevent（用户态按 `SUBSYSTEM` 过滤）加 60 秒 timerfd |
| 链接 | `libhealth_aidl_impl`、`libhealthloop`、`libbatterymonitor` | AIDL 生成的 `BnHealth` 与 `libbase` |

改写的三个原因：本机只有 PM8150B 一颗 PMIC，两颗 psy 的属性集固定，参考实现的设备
扫描与抽象都用不上；参考实现的 60 秒采样是插拔通知延迟的来源；节点只在有人问时读一次，
空闲时这个进程不被唤醒。

## 字段来源

| HealthInfo 字段 | 节点 | 换算 |
|:--|:--|:--|
| `chargerUsbOnline` | `usb/online` | 非 0 即在线 |
| `chargerAcOnline`、`chargerWirelessOnline`、`chargerDockOnline` | 无对应节点 | 保持缺省 false，本机只接入 USB 一路充电输入 |
| `batteryPresent` | `battery/present` | 非 0 即存在 |
| `batteryLevel` | `battery/capacity` | 原值 |
| `batteryStatus` | `battery/status` | 字符串映射，见 `PowerSupply.cpp` |
| `batteryHealth` | `battery/health` | 字符串映射；JEITA 的 Warm 与 Cool 折成 GOOD、Hot 折成 OVERHEAT |
| `batteryVoltageMillivolts` | `battery/voltage_now` | 微伏除以 1000 |
| `batteryCurrentMicroamps` | `battery/current_now` | 原值，驱动已按 power_supply 的约定把放电写成负数 |
| `batteryTemperatureTenthsCelsius` | `battery/temp` | 原值，驱动按 0.1 摄氏度上报 |
| `batteryChargeCounterUah` | `battery/charge_now` | 原值 |
| `batteryFullChargeUah` | `battery/charge_full` | 原值 |
| `batteryFullChargeDesignCapacityUah` | `battery/charge_full_design` | 位于 `[100 000, 100 000 000)` 区间内时保留，否则写 0 |
| `batteryTechnology` | `battery/technology` | 原字符串 |

单项事务另有 `getEnergyCounterNwh`，读取 `battery/energy_now`（微瓦时）乘 1000。

下列字段按缺失处理；带单项事务的字段在事务里返回 `EX_UNSUPPORTED_OPERATION`，
`getHealthInfo()` 写入缺省值：

| 字段 | 缺席原因 |
|:--|:--|
| `batteryCapacityLevel` | 驱动刻意省略 `capacity_level`，理由见内核补丁 0008 的注释（CRITICAL 会触发框架立即关机） |
| `batteryCurrentAverageMicroamps` | 驱动未导出 `current_avg` |
| `batteryCycleCount` | 驱动未导出 `cycle_count` |
| `batteryChargeTimeToFullNowSeconds` | 驱动未导出 `time_to_full_now`，按 AIDL 约定写 -1 |
| `batteryHealthData` | 制造日期、首次使用日期、健康度与序列号节点缺失 |
| `chargingPolicy`、`chargingState` | 驱动未导出充电策略与充电状态节点 |
| `diskStats` | 与参考实现一致，交由 storaged 自己的采样路径 |
| `storageInfos` | UFS 寿命估计由 vold 的 IdleMaint 直接读取 `health_descriptor` |
| `hingeInfos` | 本机为平板形态 |

`getHealthInfo()` 的缺省值：`batteryCapacityLevel` 为 `UNSUPPORTED`，
`batteryChargeTimeToFullNowSeconds` 为 -1，`batteryStatus` 与 `batteryHealth` 为
`UNKNOWN`，`batteryHealthData` 为 `nullopt`；`batteryCycleCount`、
`batteryCurrentAverageMicroamps`、`chargingState`、`chargingPolicy`、
`maxChargingCurrentMicroamps` 与 `maxChargingVoltageMicrovolts` 保持类型缺省值 0；其中
`chargingState` 与 `chargingPolicy` 的 0 值都是 `INVALID`。

## 更新时机

| 触发 | 动作 |
|:--|:--|
| `SUBSYSTEM=power_supply` 的 uevent | 读取一次；四个充电在线位、`present`、`level`、`status`、`health`、`capacityLevel` 任一变化就推送 |
| 60 秒心跳 | 无条件读取一次并推送完整快照，满足接口要求的周期上报 |
| `update()` 事务 | 立即采样并推送，清理已终止的回调宿主后照常回包成功 |
| `registerCallback` | 登记后立即给新回调送一份快照 |
| `getHealthInfo` 与各单项事务 | 直接读取节点，使用实时值 |

电流、电压与温度每次都有波动，排除在变化判定之外；它们随下一次状态变化或心跳一起
送出。
登记回调时用 `AIBinder_linkToDeath()` 登记死亡通知，宿主进程终止时在死亡回执里立即
把条目移出列表；每次推送前仍用 `AIBinder_isAlive()` 清理残留的死回调，`healthInfoChanged` 是
oneway 事务，发送失败在客户端侧无法观察，两处检查一起保证列表里没有死条目。`update()`
在清理死回调之后返回成功：AOSP 框架的 `HealthRegCallbackAidl.registerCallback()` 只捕获
`RemoteException`，把 `STATUS_CALLBACK_DIED` 抛成 `ServiceSpecificException` 后会终止
`BatteryService.onStart`，让 `system_server` 反复重启。

## 内核侧

补丁 `0040-power-supply-pm8150b-request-input-irqs.patch` 给 `pm8150b_battery` 申请
`usbin-plugin` 与 `dc-in` 两个 SPMI 外围中断，中断里对 `usb` 与 `battery` 两颗 psy
调用 `power_supply_changed()`。设备树里的中断号写在
`shared/dts/sm8250-huawei-dby-w09.dts` 的 `battery@1000` 节点上，四元组是 sid、外围、
外围内位号与触发方式，位号与 `INT_RT_STS` 的第 4 位一致。中断保持无状态，属性值仍由
`get_property` 现算，因此中断丢失只会退化回 60 秒心跳。

容量由电量计在后台重算，SMB5 的充电终止与再充由 CHGR 与 FG 的子外设处理，这两类变化
缺少 `power_supply` uevent，上面的输入中断也未覆盖。心跳因此同时承担电池容量与充电
状态的同步，最长 60 秒。要给它们各自接中断，需要按 SMB5 的 CHGR 与 FG 的 SOC 子外设
补齐位号并在实机上确认。

## 关屏充电

参考实现的同一份二进制带着 `--charger` 参数兼作关屏充电的界面，用 libpng 画进度图，
参考实现的 rc 里另有一个 `vendor.charger` 服务。本单元省略这一支：可执行文件只实现
`IHealth`，rc 里只有服务本身，因此关机状态接入电源时设备按正常流程开机，充电由内核
完成。镜像里因此省略参考实现的二进制，`libpng` 也无需携带。

## 存储支

`IStorage.garbageCollect(timeoutSeconds, callback)` 用 libfstab 读取默认 fstab，读取第一条
带 `sysfs_path` 的条目（本机是 userdata，指向
`/sys/devices/platform/soc@0/1d84000.ufshc`），然后按驱动的约定执行：

1. 读取 UFS 主机的 `manual_gc`。`disabled` 表示无法进行手动回收，直接结束。
2. `manual_gc` 为 `off` 或空、且 `attributes/wb_avail_buf` 为 `0x0000000A`（写缓冲已
   排空）时无需继续回收，结束。
3. 否则写 `1` 触发一轮，等待 2 秒再看；累计超过 `timeoutSeconds` 只结束等待，按成功
   处理。
4. 结束时写 `0` 停止手动回收。

结果经 `IGarbageCollectCallback.onFinish()` 上报，回包固定是 `ok`，与参考实现一致。
服务是 lazy 的，rc 里带 `disabled`、`oneshot` 与 `interface aidl`，被请求时由 init 拉起，
事务结束进程退出。

## 策略与清单

| 项 | 位置 |
|:--|:--|
| 构建声明 | 单元根的 `Android.bp`，两个 `cc_binary` |
| rc | `../health.rc` 与 `../health-storage.rc` |
| VINTF 片段 | `../vintf/android.hardware.health.xml` 与 `../vintf/android.hardware.health.storage.xml` |
| exec 类型 | `../selinux/vendor_file_contexts`，两个二进制分别标 `hal_health_default_exec` 与 `hal_health_storage_default_exec` |
| 域与规则 | `../selinux/vendor_sepolicy.cil`，含两条读电池节点与两条写 UFS 节点的许可 |
| 清单 | `../lists/health.list`，产物根 `health-root` |

电池的两个节点留在通用的 `sysfs` 类型上，读取许可沿用本配方已有的
`(allow hal_health_default sysfs (file ...))`；uevent 套接字使用平台给
`hal_health_server` 的 `netlink_kobject_uevent_socket` 许可，本实现省略内核侧过滤，因此
无需 `bpfdomain` 属性。

## 文件

| 文件 | 内容 |
|:--|:--|
| `main.cpp` | 服务注册与 epoll 循环：binder 派发、60 秒心跳、uevent 监听 |
| `Health.h`、`Health.cpp` | `BnHealth` 的实现、快照的推送策略与回调维护 |
| `PowerSupply.h`、`PowerSupply.cpp` | sysfs 节点的读取、枚举映射与单位换算 |
| `Storage.h`、`Storage.cpp` | `BnStorage` 的实现与 UFS 手动回收的时序 |
| `storage_main.cpp` | 存储支的 lazy 服务注册 |
| `Android.bp` | 两个 cc_binary |
