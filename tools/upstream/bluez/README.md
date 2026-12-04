# BlueZ HOGP 补丁

华为磁吸键盘的 HID over GATT 服务中，CCC 描述符拒绝读取。BlueZ 5.87 的 `profiles/input/hog-lib.c: ccc_read_cb()` 在读取失败后直接放弃订阅，导致 `uhid` 输入设备不会创建。补丁在读取失败时仍然写入通知使能并继续队列处理。

## 构建

在主机交叉编译，使用设备上的头文件与库作为 sysroot。本地源码位于
`src/bluez-5.87`，sysroot 位于 `toolchains/arm64-sysroot`。目录缺失时，从
kernel.org 取回 5.87 源码并解压到 `src/`。

```bash
cd src/bluez-5.87
patch -p1 < ../../tools/upstream/bluez/0001-hog-ccc-read-failure.patch

SYS=toolchains/arm64-sysroot
PKG_CONFIG_LIBDIR="$SYS/usr/lib/pkgconfig:$SYS/usr/share/pkgconfig" \
PKG_CONFIG_SYSROOT_DIR="$SYS" \
CPPFLAGS="-I$SYS/usr/include" \
CFLAGS="--sysroot=$SYS -I$SYS/usr/include -O2" \
LDFLAGS="--sysroot=$SYS -L$SYS/usr/lib -L$SYS/lib" \
./configure --host=aarch64-linux-gnu --build=x86_64-pc-linux-gnu \
  --prefix=/usr --sysconfdir=/etc --localstatedir=/var --runstatedir=/run \
  --libexecdir=/usr/lib --libdir=/usr/lib \
  --disable-tools --disable-monitor --disable-cups --disable-obex \
  --with-udevdir=/usr/lib/udev \
  --with-dbusconfdir=/usr/share/dbus-1 \
  --with-dbussystembusdir=/usr/share/dbus-1/system-services \
  --with-dbussessionbusdir=/usr/share/dbus-1/services \
  --with-systemdsystemunitdir=/usr/lib/systemd/system

make -j"$(nproc)"
aarch64-linux-gnu-strip src/bluetoothd -o bluetoothd
```

sysroot 需要设备上的 `usr/include`、`usr/lib/lib*.so*`、`usr/lib/*.so`、`usr/lib/crt*.o`、`usr/lib/Scrt1.o`、`usr/lib/libc_nonshared.a`、`usr/lib/ld-linux-aarch64.so.1`、`usr/lib/glib-2.0`、`usr/lib/dbus-1.0`、`usr/lib/pkgconfig`、`usr/share/pkgconfig`，以及 `/lib -> usr/lib` 符号链接。

## 部署

```bash
scp bluetoothd root@10.0.0.2:/usr/local/libexec/bluetooth/bluetoothd
ssh root@10.0.0.2 'chmod 755 /usr/local/libexec/bluetooth/bluetoothd'
```

`/etc/systemd/system/bluetooth.service.d/override.conf`：

```ini
[Service]
ExecStart=
ExecStart=/usr/local/libexec/bluetooth/bluetoothd
```

执行 `systemctl daemon-reload` 与 `systemctl restart bluetooth` 后生效。
