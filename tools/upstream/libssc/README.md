# libssc CCT 补丁

更新时间：2026-12-15 09:53 +08:00

DBY-W09 的 TCS3408 由 SDSP 固件驱动。`ambient_light` 报文的第一项是照度
（lux），第二项是相关色温（K），其余项为厂商保留值。上游 libssc 的
`libssc-sensor-light.c` 只读取 `intensity[0]`，色温被丢弃。

补丁在 `SSCSensorLight` 上增加：

- `cct-measurement` 信号，参数为 `gfloat`，单位为 K；
- `ssc_sensor_light_get_cct()`，返回最近一次收到的色温；
- `ssccli --sensor light` 同时输出 `Light sensor CCT: <值> K`。

补丁同时修正 GIR 生成条件：Arch 的 `gobject-introspection-runtime` 提供
pkg-config 文件但缺少 `g-ir-scanner`，改为在扫描器可用时才生成 GIR。

既有 `measurement` 信号的参数列表保持原样，`iio-sensor-proxy` 等现有
调用方无需修改。

## 构建

在设备上以 root 执行。源码版本 `0.4.4`，构建到独立前缀
`/usr/local/loaf-libssc`，避免覆盖系统包提供的 `/usr/lib/libssc.so`。

设备需要 `base-devel`（`gcc`、`pkgconf`）、`meson`、`ninja`、`glib2`、`libqmi`
（提供 `qmi-glib`）、`protobuf-c`（提供 `libprotobuf-c` 与 `protoc-gen-c`）与
`protobuf`（提供 `protoc`）。`g-ir-scanner` 由 `gobject-introspection` 提供，
缺少时补丁跳过 GIR 生成，其余构建照常完成。

补丁位于仓库的 `tools/upstream/libssc/0001-light-expose-cct.patch`，先传到设备：

```bash
adb push tools/upstream/libssc/0001-light-expose-cct.patch /root/
```

在设备上执行：

```bash
curl -LO https://codeberg.org/DylanVanAssche/libssc/archive/v0.4.4.tar.gz
tar -xf v0.4.4.tar.gz
cd libssc
patch -p1 < /root/0001-light-expose-cct.patch
meson setup build --prefix=/usr/local/loaf-libssc --libexecdir=lib
meson compile -C build
meson install -C build
```

## 验证

```bash
LD_LIBRARY_PATH=/usr/local/loaf-libssc/lib \
	/usr/local/loaf-libssc/bin/ssccli --sensor light --timeout 3
```

输出应同时包含：

```
Light sensor measurement: 143.800003 Lux
Light sensor CCT: 3798.654053 K
```

libssc 的 CCT 数据供 `tools/device/loaf-alsd` 使用，后者把属性发布到会话
D-Bus，再由 `tools/device/kwin-ambient-color` 应用。
