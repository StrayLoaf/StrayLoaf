# vendor/gnss

更新时间：2026-12-16 21:28 +08:00

DBY-W09 在 Android 16 AOSP GSI 上的 GNSS HAL。`IGnss/default`（AIDL V6）直接控制
AG3335 的电源节点 `/dev/airoha_gps` 与 SE0 串口 `/dev/ttyHS1`，完成固件唤醒、
`$PAIR` 初始化与 NMEA 解析，不依赖原厂 anld 守护进程与私有 socket。

## 接口与扩展

`IGnss` 声明为 V6。Android 16 的框架兼容矩阵（FCM 202504）接受 `android.hardware.gnss`
的 2 至 6，框架的 JNI 在 `getInterfaceVersion() >= 2` 时走 AIDL 路径，本机固件固定
1 Hz 输出，不声明调度能力。

配套扩展都提供非空实例，其中 `IGnssConfiguration`、`IGnssMeasurementInterface`、
`IGnssPowerIndication`、`IGnssDebug`、`IAGnss`、`IAGnssRil`、`IGnssVisibilityControl`、
`IGnssAntennaInfo` 与 `IGnssAssistanceInterface` 按接口要求返回对象；当前实现只保留
定位、卫星状态与 NMEA 回调，其余方法返回成功，测量、导航电文与地理围栏留待后续。

## 硬件初始化

`AirohaDevice::Start()` 的时序：

1. 打开 `/dev/ttyHS1` 并设为 921600 8N1、无流控，再打开 `/dev/airoha_gps`。
2. 经 `0xc0ad` 断电 300 ms 后上电，等待固件启动横幅 `$PAIR021` 或 `$TMS_info_init`。
   芯片的 SPI flash 保存出厂固件，主机不需要重新下发镜像。
3. 经 `0xc0ae` 把 GPIO169 拉低 50 ms 再拉高，固件退出 UART 睡眠并返回 `$PAIR012*39`。
4. 依次发送 `$PAIR382,1`（关闭 UART 睡眠）、`$PAIR100,1,0`（ASCII NMEA 输出）
   与 `$PAIR002`（启动 GNSS 子系统），每条命令等待 `$PAIR001` 的最终成功应答。

`Stop()` 断电并关闭两个节点，供没有定位请求时回收功耗。串口同时存在 NMEA 文本与
固件二进制调试帧，读取端按 `$...*HH` 与 XOR 校验筛选完整语句，非文本字节直接跳过。

## NMEA 字段映射

| 输出 | 来源 | 说明 |
|:--|:--|:--|
| 位置 | GGA + RMC | 经纬度、海拔与 HDOP 来自 GGA，状态与速度、航向来自同秒的 RMC |
| 定位标记 | GGA 的定位质量与 RMC 的 A/V | 只在 RMC 状态为 A 且 GGA 质量大于 0 时上报位置 |
| 水平精度 | GGA 的 HDOP 乘 5 米 | 按 UERE 约 5 米估算 |
| 垂直精度 | GSA 的 VDOP 乘 5 米 | 缺 VDOP 时按 HDOP 的 1.5 倍估算 |
| 时间戳 | RMC 的 UTC 日期与时间 | 同时写入 `elapsedRealtime` 的单调时钟纳秒与 1 ms 不确定度 |
| 卫星 | GSV 与 GSA | GSV 的仰角、方位与载噪比，GSA 的可见卫星标记 `USED_IN_FIX` |
| NMEA 回调 | 全部标准语句 | `startNmea()` 后逐条转发，带 CRLF |

卫星列表按 ZDA 所在的历元汇总，随后清空等待下一秒的 GSV 填充。位置在 RMC 到达时
上报，因此每一秒的 RMC 只触发一次 `gnssLocationCb()`。

## 权限与节点

`vendor/gnss.rc` 以 `gps` 用户启动服务，并把两个节点归到 `gps:system` 0660；
`vendor/ueventd.rc` 同时给 ueventd 一份相同属主的规则。`vendor_sepolicy.cil` 定义
`hal_gnss_default` 域，两个节点标为平台的 `gnss_device`，服务名沿用平台的
`hal_gnss_service`。VINTF 片段为 `vendor/vintf/android.hardware.gnss.xml`，设备特性
清单为 `vendor/permissions/android.hardware.location.gps.xml`。
