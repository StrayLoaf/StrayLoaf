# hexagonrpcd 补丁

更新时间：2026-12-24 18:48 +08:00

DBY-W09 的传感器运行在 SDSP（主线里的 SLPI，`0x5c00000`）。固件里的传感器框架在初始化时要通过 FastRPC 反向隧道向 AP 请求注册表与配置文件，并在改动后写回。上游 `hexagonrpcd` 只提供只读的文件服务，未实现固件调用的 `sns_registry` 本地接口，因此传感器无法注册。

补丁序列来自三星 Galaxy Tab S8（SM-X800）主线的 pmaports 叠加层（`aaronsb/sm-x800-linux`，仓库内 `pmaports-overlay/temp/hexagonrpcd/`），前七个原样保留；第八个是本项目补充。

| 补丁 | 作用 |
|:--|:--|
| 0001 | HexagonFS 增加 create、write、truncate、unlink、rename |
| 0002 | `apps_std` 支持 `fopen` 的 `w`/`a`/`r+` 与 `fwrite`、`fsync`、`fremove`、`ftrunc` |
| 0003 | 监听循环对未知请求作答并读取输入，避免固件挂起 |
| 0004 | 把注册表父目录整目录映射给固件（`sns_reg_version`、`temp.json` 可写） |
| 0005 | 修正文件描述符生命周期与写路径 |
| 0006 | 实现 `sns_registry` 本地接口（handle 3、method 0，`get_property`） |
| 0007 | 标准输出行缓冲，日志完整保留 |
| 0008 | 映射 `/odm/etc/sensors/config`；`get_property` 在内核缺属性时回退到文件树的 `socinfo`；属性表改为 DBY-W09 |

## 构建

源码使用上游 `linux-msm/hexagonrpc`，上游提交为 `598b591`。源码放在本机任意目录，下述命令以 `../hexagonrpc` 为例：

```bash
REPO=$(git rev-parse --show-toplevel)
git clone https://github.com/linux-msm/hexagonrpc.git ../hexagonrpc
cd ../hexagonrpc
for p in "$REPO"/tools/upstream/hexagonrpc/*.patch; do git apply "$p"; done
```

编译需要目标内核的 `misc/fastrpc.h`（ioctl 定义，含 `INIT_ATTACH_SNS`）。内核版本与配方 `recipe/dby-w09/archlinux/recipe.yaml` 的 `ingredient.kernel.version` 一致，当前为 7.3.10。在源码根目录导出，`.tmp/kheaders` 随之落在该目录：

```bash
curl -LO https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-7.3.10.tar.xz
tar -xf linux-7.3.10.tar.xz
make -C linux-7.3.10 ARCH=arm64 headers_install INSTALL_HDR_PATH=$PWD/.tmp/kheaders
```

交叉编译需要 `meson`、`ninja`、`aarch64-linux-gnu-gcc` 与对应的 binutils、`pkg-config`。交叉文件放在源码根目录，include 路径写成绝对路径：Meson 在 `build` 目录执行编译，相对路径会解析到该目录。`$PWD` 在写入交叉文件时展开为源码根目录。

```bash
cat > aarch64-cross.ini <<EOF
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
c_args = ['-I$PWD/.tmp/kheaders/include']
EOF

meson setup build --cross-file aarch64-cross.ini --prefix=/usr
ninja -C build hexagonrpcd/hexagonrpcd
```

`tools/sscregistrygen` 依赖宿主机的 json-c，交叉构建时会失败，略过即可，只编译 `hexagonrpcd/hexagonrpcd`。

## 部署

- 可执行文件：`/usr/bin/hexagonrpcd`
- 服务：`tools/sd-rootfs/hexagonrpcd-sdsp.service`。`ExecStartPre` 把 `/sys/devices/soc0` 链接为文件树的 `socinfo`，随后执行 `hexagonrpcd -f /dev/fastrpc-sdsp -d sdsp -s -R /usr/share/qcom/sm8250/HUAWEI/dby-w09`；`ExecStartPost` 以 `ssccli --sensor accelerometer --timeout 1` 探测 SSC 就绪，成功后重启 `iio-sensor-proxy`
- 文件树：`/usr/share/qcom/sm8250/HUAWEI/dby-w09/`，含 `sensors/config/`、`sensors/sns_reg.conf`、`sensors/persist/` 与 `socinfo`。内容由 `tools/device/sensor-files-pull.sh <目标目录>` 在鸿蒙侧打包获取并按布局展开

## 已知限制

- 固件请求的 `hw_platform`、`platform_subtype` 等属性在内核 `soc0` 里没有对应项，目前回退到文件树的 `socinfo` 目录；该目录尚未填入原厂值，回答为空字符串。传感器仍能注册，但注册表按平台挑选配置的逻辑无法复核。
- 注册表里的 `placement` 全为零，`libssc` 的旋转结果为恒等变换。
