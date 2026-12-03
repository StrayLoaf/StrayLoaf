# vendor/wifi-hal

DBY-W09 的 legacy `wifi_hal` 函数表（`init_wifi_vendor_hal_func_table`）。AOSP 的
`libwifi-hal` 只带 fallback 表，qcacld 那份需要 qcacld 的头文件与 vendor 命令，而本机无线
走 mainline 的 ath11k，因此自写一份：接口枚举、特性位、管制域与通道表；扫描、关联、密钥与
建虚接口交给 wificond 与 wpa_supplicant 直接对 nl80211 完成。

## 当前接线状态

源码已收在仓库里，尚未接入构建：

- 目录下没有 `Android.bp`，配方里也没有对应的 `build.soong` 声明。
- 现役的 vendor 镜像用的仍是模拟器 vendor 分区里那份参考实现（`lib64/libwifi-hal.so`，
  见 `../lists/vendor-hal.list` 的无线段）。
- 接入时需要三项：一份 `cc_library_shared` 的 `Android.bp`（模块名 `libwifi-hal`，
  `vendor: true`）、配方里一个 `build.soong` 单元把产物落到 `lib64/libwifi-hal.so`、
  `/vendor/etc/wifi/vendor_hals/*.xml` 里的条目指向它。

## 文件

| 文件 | 内容 |
|:--|:--|
| `hal.c` | 函数表入口与各函数实现 |
| `nl80211.c`、`nl80211.h` | netlink 的查询与事件订阅 |
