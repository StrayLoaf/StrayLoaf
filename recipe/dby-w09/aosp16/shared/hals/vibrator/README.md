# vendor/vibrator-hal

更新时间：2026-12-15 09:54 +08:00

DBY-W09 的 ERM 转子马达 HAL。用户态经 evdev 的力反馈接口下发一次通断，马达的
振幅与时长由内核的 `ff-memless` 定时器维持。

## 接口与版本

| 项 | 内容 |
|:--|:--|
| HAL | `android.hardware.vibrator`，AIDL V3 |
| 接口 | `IVibrator`、`IVibratorManager` |
| 实例名 | 两个接口都是 `default` |
| 服务名（`IVibrator`） | `android.hardware.vibrator.IVibrator/default` |
| 服务名（`IVibratorManager`） | `android.hardware.vibrator.IVibratorManager/default` |
| 构建模块 | `android.hardware.vibrator-service.dby`（`cc_binary`，`vendor: true`） |
| 产物 | `/vendor/bin/hw/android.hardware.vibrator-service.dby` |
| 依赖库 | `/vendor/lib64/android.hardware.vibrator-V3-ndk.so` |

两个服务由同一个进程注册，共用一颗马达实例，避免两个进程内对象各自持有
`/dev/input/event*` 的文件描述符而互相覆盖效果。

VINTF 片段与 rc 由配方目录提供：

- `../../vendor/vintf/android.hardware.vibrator.xml`，`IVibrator` 与
  `IVibratorManager` 都按版本 3 声明
- `../../vendor/vibrator.rc`

据现有记录，V4 相对 V3 只给回调参数增加 `@nullable` 标注，方法集与事务号相同。
本机 AOSP 树只有 V1 至 V3 与 `current`，没有 V4 的 stable AIDL，这处差异待确认。
Android 16 的框架兼容矩阵（FCM 202504）只声明到 3，因此选用 V3。

## 硬件通路

马达由 tlmm 的 gpio72 通断控制，内核侧是通用的 `gpio-vibrator`，经
`input_ff_create_memless` 暴露 `EV_FF` 与 `FF_RUMBLE`，没有振幅控制。设备树节点在
`../../dts/sm8250-huawei-dby-w09.dts` 的 `vibrator` 节点：`compatible` 为
`gpio-vibrator`，`enable-gpios` 指向 `&tlmm 72`；`../../patches/` 下没有对应的内核
补丁。

服务扫描 `/dev/input/event*`，用 `EVIOCGNAME` 读取设备名，匹配驱动里固定的
`gpio-vibrator`；节点编号随 probe 顺序变化，无法固定。随后校验
`EVIOCGBIT(0, ...)` 含 `EV_FF`、`EVIOCGBIT(EV_FF, ...)` 含 `FF_RUMBLE`。

播放流程：

1. `EVIOCSFF` 上传一个 `FF_RUMBLE` 效果，`strong_magnitude` 写入最大值，
   `replay.length` 写入请求的时长，`replay.delay` 为 0。
2. 向节点写入一个 `EV_FF`、`code` 为效果 id、`value` 为 1 的事件，马达通电。
3. 内核的 `ff-memless` 定时器到点后断电；用户态按同样时长等待，到时再写入一次
   `value` 为 0 的事件并 `EVIOCRMFF` 删除效果。
4. `off()` 与新的 `on()` 都立即执行第 3 步，`generation` 递增让后台线程放弃
   旧请求的回调。

## 能力与入口

`getCapabilities()` 返回 0，未声明任何能力位；框架因此按单路马达直接调用
`IVibrator.on()`。

| 入口 | 行为 |
|:--|:--|
| `on(timeoutMs)` | 时长非正数返回 `EX_ILLEGAL_ARGUMENT`，其余按请求通断 |
| `perform(CLICK/TICK, LIGHT/MEDIUM/STRONG)` | 通断 100 ms，返回实际时长 |
| `perform()` 的其他效果或强度 | 返回 `EX_UNSUPPORTED_OPERATION`，记录 `ERROR` 日志 |
| `getSupportedEffects()` | `{CLICK, TICK}` |
| `setAmplitude()`、`setExternalControl()` | `EX_UNSUPPORTED_OPERATION` |
| 组合效果、PWLE、常开效果、频率控制 | `EX_UNSUPPORTED_OPERATION` |
| `getCompositionDelayMax()`、`getCompositionSizeMax()`、`getPrimitiveDuration()`、`getResonantFrequency()` 等 | 返回 0，状态为成功 |
| `getSupportedPrimitives()`、`getSupportedAlwaysOnEffects()`、`getBandwidthAmplitudeMap()`、`getSupportedBraking()`、`getFrequencyToOutputAccelerationMap()` | 返回空列表，状态为成功；这些方法各记录一条 `INFO` 日志 |
| `getPwleV2PrimitiveDurationMaxMillis()`、`getPwleV2PrimitiveDurationMinMillis()`、`getPwleV2CompositionSizeMax()` | 返回 0，状态为成功 |
| `composePwleV2()` | `EX_UNSUPPORTED_OPERATION` |

`VibratorManager` 只上报一个 `vibratorId`（0）。`prepareSynced()`、`triggerSynced()`、
`cancelSynced()`、`clearSessions()` 返回 `EX_UNSUPPORTED_OPERATION`；`startSession()`
同时返回空会话与 `EX_UNSUPPORTED_OPERATION`；`getVibrator()` 收到其他 id 返回
`EX_ILLEGAL_ARGUMENT`。

## SELinux

域与 exec 类型在 `../../selinux/vendor_sepolicy.cil` 里声明：

- 服务域 `hal_vibrator_default`，进入 `hal_vibrator` 与 `hal_vibrator_server`
  属性。
- 二进制 `hal_vibrator_default_exec`，`vendor_file_type`，`init` 到服务域的
  过渡与读执行许可同处声明。
- 设备节点：平台只给 `hal_vibrator` 访问 `sysfs_vibrator`，`/dev/input` 的
  许可由本仓库补充——目录的检索与属性读取，event 节点的打开、读写、`ioctl` 与
  `getattr`，类型是平台的 `input_device`。

服务名由平台的 `plat_service_contexts` 映射到 `hal_vibrator_service`，vendor
侧直接沿用。exec 类型在 `../../selinux/vendor_file_contexts` 里按二进制路径
标记。

## rc 与启动

`../../vendor/vibrator.rc` 铺成 `/vendor/etc/init/vibrator-default.rc`：

```
service vendor.vibrator-default /vendor/bin/hw/android.hardware.vibrator-service.dby
    class hal
    user system
    group input
    shutdown critical
```

`group input` 用于打开 `/dev/input/event*`（`root:input` 0660）。`shutdown critical`
只改变关机阶段的终止行为；服务是普通的非 `oneshot` 服务，进程退出后由 init 重启。
框架在服务缺席期间无法获得控制器，开机时的振动会丢失。

## 失败模式与已知限制

- 扫描无 `gpio-vibrator` 节点时 `main` 用 `LOG(FATAL)` 终止，错误信息给出
  驱动加载、gpio72 占用与节点存在性三个排查方向；`init` 随后重启服务。
- `EVIOCSFF` 或写事件失败只记日志，`on()` 仍返回成功，客户端无从感知这次
  丢失的振动。这是能力查询与实际效果之间唯一的误差来源。
- 马达只有两态，`EffectStrength` 只用于判定参数是否合法，输出保持两态。
- 同一时刻只保留一个效果 id；新的请求顶掉旧的，旧请求的 `onComplete` 被
  抑制。`off()` 与后台线程回调之间存在竞态：回调已开始执行时无法撤销，
  与 AIDL 允许迟到回调的约定一致。
- 时长精度受 `ff-memless` 定时器与调度延迟影响，短于 10 ms 的请求实际体感
  接近一次瞬时通断。
