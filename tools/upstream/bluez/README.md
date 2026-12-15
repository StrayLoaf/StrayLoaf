# BlueZ HOGP 补丁

更新时间：2026-12-15 09:53 +08:00

华为磁吸键盘的 HID over GATT 服务中，CCC 描述符拒绝读取。BlueZ 5.87 的 `profiles/input/hog-lib.c: ccc_read_cb()` 在读取失败后放弃订阅，导致 `uhid` 输入设备无法创建。补丁在读取失败时仍然写入通知使能并继续队列处理。

## 构建

在主机交叉编译，以设备根文件系统作为 sysroot。源码目录与 sysroot 分别由环境变量 `SRC`、`SYS` 指定。源码缺失时下载 5.87 发布包：

```bash
curl -LO https://mirrors.edge.kernel.org/pub/linux/bluetooth/bluez-5.87.tar.xz
tar -xf bluez-5.87.tar.xz -C /path/to/src
```

同目录的 `build.sh` 完成补丁检查与应用、配置、编译与 strip。脚本以反向预演检查补丁是否已经应用，未应用时应用同目录的 `0001-hog-ccc-read-failure.patch`：

```bash
tools/upstream/bluez/build.sh

# 指定其他源码或 sysroot
SRC=/path/to/bluez-5.87 SYS=/path/to/arm64-sysroot tools/upstream/bluez/build.sh
```

主机需要 `aarch64-linux-gnu-gcc`、对应的 binutils 与 `pkg-config`。

sysroot 需要设备上的 `usr/include`、`usr/lib/lib*.so*`、`usr/lib/*.so`、`usr/lib/crt*.o`、`usr/lib/Scrt1.o`、`usr/lib/libc_nonshared.a`、`usr/lib/ld-linux-aarch64.so.1`、`usr/lib/glib-2.0`、`usr/lib/dbus-1.0`、`usr/lib/pkgconfig`、`usr/share/pkgconfig`，以及 `/lib -> usr/lib` 符号链接。

## 部署

构建产物为源码目录下的 `bluetoothd`。

```bash
scp "$SRC/bluetoothd" root@10.0.0.2:/usr/local/libexec/bluetooth/bluetoothd
ssh root@10.0.0.2 'chmod 755 /usr/local/libexec/bluetooth/bluetoothd'
```

`/etc/systemd/system/bluetooth.service.d/override.conf`：

```ini
[Service]
ExecStart=
ExecStart=/usr/local/libexec/bluetooth/bluetoothd
```

执行 `systemctl daemon-reload` 与 `systemctl restart bluetooth` 后生效。
