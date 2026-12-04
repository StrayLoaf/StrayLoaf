# hexagonrpcd 补丁

DBY-W09 的传感器运行在 SDSP（主线里的 SLPI，`0x5c00000`）。固件里的传感器框架在初始化时要通过 FastRPC 反向隧道向 AP 索取注册表与配置文件，并在改动后写回。上游 `hexagonrpcd` 只提供只读的文件服务，也不实现固件调用的 `sns_registry` 本地接口，因此传感器不会注册。

补丁序列来自三星 Galaxy Tab S8（SM-X800）主线的 pmaports 叠加层（`aaronsb/sm-x800-linux`，仓库内 `pmaports-overlay/temp/hexagonrpcd/`），前七个原样保留；第八个是本机补充。

| 补丁 | 作用 |
|:--|:--|
| 0001 | HexagonFS 增加 create、write、truncate、unlink、rename |
| 0002 | `apps_std` 支持 `fopen` 的 `w`/`a`/`r+` 与 `fwrite`、`fsync`、`fremove`、`ftrunc` |
| 0003 | 监听循环对未知请求作答并取回输入，避免固件挂住 |
| 0004 | 把注册表父目录整目录映射给固件（`sns_reg_version`、`temp.json` 可写） |
| 0005 | 修正文件描述符生命周期与写路径 |
| 0006 | 实现 `sns_registry` 本地接口（handle 3、method 0，`get_property`） |
| 0007 | 标准输出行缓冲，日志不丢 |
| 0008 | 映射 `/odm/etc/sensors/config`；`get_property` 在内核缺属性时回退到文件树的 `socinfo`；属性表改为 DBY-W09 |

## 构建

需要目标内核的 `misc/fastrpc.h`（ioctl 定义，含 `INIT_ATTACH_SNS`）。先导出内核头：

```bash
make -C src/linux-7.3.1 ARCH=arm64 headers_install INSTALL_HDR_PATH=$PWD/.tmp/kheaders
```

源码取上游 `linux-msm/hexagonrpc` 的 `598b591`，依次应用八个补丁后交叉编译：

```bash
git clone https://github.com/linux-msm/hexagonrpc.git
cd hexagonrpc && git checkout 598b591
for p in /path/to/tools/upstream/hexagonrpc/*.patch; do git apply "$p"; done

meson setup build --cross-file src/aarch64-cross.ini --prefix=/usr
ninja -C build hexagonrpcd/hexagonrpcd
```

交叉文件只需指定 `aarch64-linux-gnu-gcc` 与头文件路径：

```ini
[binaries]
c = 'aarch64-linux-gnu-gcc'
ar = 'aarch64-linux-gnu-ar'
strip = 'aarch64-linux-gnu-strip'
pkg-config = 'pkg-config'

[host_machine]
system = 'linux'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'

[built-in options]
c_args = ['-I.tmp/kheaders/include']
```

`tools/sscregistrygen` 依赖宿主机的 json-c，交叉构建时会失败，略过即可，只编译 `hexagonrpcd/hexagonrpcd`。

## 部署

- 可执行文件：`/usr/bin/hexagonrpcd`
- 服务：`tools/sd-rootfs/hexagonrpcd-sdsp.service`，以 `-f /dev/fastrpc-sdsp -d sdsp -s` 启动
- 文件树：`/usr/share/qcom/sm8250/HUAWEI/dby-w09/`，布局见 `DevDocs/bringup/sensor-bringup-notes.md`

## 已知限制

- 固件请求的 `hw_platform`、`platform_subtype` 等属性在内核 `soc0` 里没有对应项，目前回退到文件树的 `socinfo` 目录；该目录尚未填入原厂值，回答为空字符串。传感器仍能注册，但注册表按平台挑选配置的逻辑无法复核。
- 注册表里的 `placement` 全为零，`libssc` 退化为单位矩阵。
