# 定位时区 provider

更新时间：2026-12-17 09:32 +08:00

DBY-W09 没有蜂窝网络，自动时区只能由定位通道提供。本目录是 AOSP 16 的
`TimeZoneProviderService` 实现，包名 `org.strayloaf.dby.timezone`，以普通系统应用形式装在
`/vendor/app/StrayLoafTimeZone/`。`IGnss` 接通之后，provider 通过 `LocationManager` 周期
请求一次 GPS 定位，按离线时区边界表得到 TZDB 时区 ID，再以系统建议的形式上报。

## 行为

- `onStartUpdates` 先读取十分钟以内的最后位置，没有时向 `GPS_PROVIDER` 注册单次定位；
  首次定位两分钟超时，失败时上报 `uncertain`。
- 每次定位结束即摘除位置请求，让 GNSS HAL 可以断电；下一轮在三十分钟后开始。这样自动
  时区开启期间 GNSS 模块只在每个周期的短暂定位阶段工作。
- 坐标落在数据库中无多边形覆盖的海域时按无法解析处理，上报 `uncertain`。
- 定位权限尚未授予时上报 `uncertain` 并每 5 秒重试，12 次后改为三十分钟周期；边界资源
  损坏才按永久失败上报。这样 provider 在 `sys.boot_completed` 之前启动时也不会被框架
  判定为永久失败。

## 离线时区边界

`assets/tzdata.bin` 由 `tools/host/tz-boundary-compact.py` 从
[timezone-boundary-builder](https://github.com/evansiroky/timezone-boundary-builder)
2025b 的 `timezones-1970.geojson.zip` 生成，几何按 0.02 度简化，共 304 个时区、944 个
多边形、73049 个点、614597 字节。数据版本与设备 tzdata 的 `2025b` 一致。生成命令：

```bash
uv run --with shapely python tools/host/tz-boundary-compact.py \
  .tmp/tz1970-2025b/combined-1970.json \
  recipe/dby-w09/aosp16/shared/apps/timezone/assets/tzdata.bin 0.02
```

上游数据采用 ODbL 1.0，见 `NOTICE`。

## 构建与安装

`build.sh` 用宿主 `javac`、`d8`、`aapt2`、`zipalign`、`zip` 与 `apksigner` 产出签名 APK，签名
密钥为 AOSP 平台测试密钥。配方的 `timezone` 单元经 `build.script` 调用本脚本，产物落
`@artifacts/timezone`；`vendor` 段把它装进 `/vendor/app/StrayLoafTimeZone/`。
`default-permissions.xml` 装进 `/vendor/etc/default-permissions/strayloaf-timezone.xml`，
`timezone.rc` 装进 `/vendor/etc/init/strayloaf-timezone.rc`，后者在 boot_completed 时以
shell 域执行 `cmd package grant` 授予精确、粗略与后台定位权限，覆盖已有用户升级 vendor
不触发默认权限重授的情形。`vendor_sepolicy.cil` 为 shell 域补了 `system_file` 的
`entrypoint` 许可；`device-overlay` 打开 `config_enablePrimaryLocationTimeZoneProvider`
并写入包名。

上机测试用 `cmd location providers add-test-provider gps` 注入北京坐标，provider 上报
`Asia/Shanghai`，框架将 `persist.sys.timezone` 设为 `Asia/Shanghai`，置信度 100；测试后
已移除测试 provider。
