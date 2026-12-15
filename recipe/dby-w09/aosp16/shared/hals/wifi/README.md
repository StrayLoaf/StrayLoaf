# vendor/wifi-hal

更新时间：2026-12-15 09:53 +08:00

DBY-W09 的 legacy `wifi_hal` 函数表（`init_wifi_vendor_hal_func_table`）。AOSP 的
`libwifi-hal` 只带 fallback 表，qcacld 那份需要 qcacld 的头文件与 vendor 命令，而本机无线
使用 mainline 的 ath11k，因此自行实现一份：接口枚举、特性位、管制域与通道表；扫描、关联、
密钥与虚接口创建由 wificond 与 wpa_supplicant 经 nl80211 完成，HAL 不参与。

## 当前接线状态

源码已收在仓库里，尚未接入构建：

- 目录下没有 `Android.bp`，配方里也没有对应的 `build.soong` 声明。
- 现役的 vendor 镜像仍使用模拟器 vendor 分区里那份参考实现（`lib64/libwifi-hal.so`，见
  [`../../lists/vendor-hal.list`](../../lists/vendor-hal.list) 的无线段）。
- 接入时需要三项：一份 `cc_library_shared` 的 `Android.bp`（模块名 `libwifi-hal`，
  `vendor: true`）、配方里一个 `build.soong` 单元把产物安装到 `lib64/libwifi-hal.so`、
  `/vendor/etc/wifi/vendor_hals/*.xml` 里的条目指向它。

第三项的来源待确认：仓库与配方里都没有这个 XML，`vendor-hal.list` 的无线段也没有对应
条目，`hal.c` 只记录 AIDL 层从该目录加载动态库。接入时按 AIDL 参考实现的样例新增这份
文件，落点与条目格式以设备上现存的样例为准。

## 编译依赖

| 依赖 | 用途 |
|:--|:--|
| `hardware_legacy/wifi_hal.h`、`hardware_legacy/gscan.h` | 函数表、特性位与通道表的结构定义，来自 `hardware/libhardware_legacy` 的头文件 |
| `libnl` | generic netlink 连接、管制域设置与通道表查询（`netlink/*.h` 与 `linux/nl80211.h`） |
| `liblog` | `__android_log_print` |

## 运行限制

- 驱动程序就绪的等待上限为 10 秒，超时返回 `WIFI_ERROR_TIMED_OUT`。
- 通道表只解析第一个 wiphy，读到首份 `NL80211_ATTR_WIPHY_BANDS` 之后停止。
- 特性位只声明基础模式与 5G，P2P、NAN、RTT、APF 一类按缺失处理，框架侧相应关闭。
- 事件循环不订阅 netlink 多播，socket 上的报文读取后丢弃，唤醒只靠内部管道。
- 内核没有 nl80211 family 时 `nl80211_open()` 失败，`wifi_initialize` 返回
  `WIFI_ERROR_UNKNOWN`；管制域设置在世界域下被 cfg80211 拒绝（`-EPERM`）时该次设置失败。

## 文件

| 文件 | 内容 |
|:--|:--|
| `hal.c` | 函数表入口与各函数实现 |
| `nl80211.c`、`nl80211.h` | netlink 连接、管制域设置与通道表查询 |
