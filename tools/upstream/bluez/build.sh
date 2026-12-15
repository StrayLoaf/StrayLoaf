#!/bin/sh
set -eu

script_dir=$(unset CDPATH; cd -- "$(dirname -- "$0")" && pwd)
SRC=${SRC:?指定 BlueZ 源码目录}
SYS=${SYS:?指定交叉编译 sysroot}
patch_file="$script_dir/0001-hog-ccc-read-failure.patch"

if [ ! -d "$SRC" ]; then
	echo "源码目录不存在: $SRC（可用 SRC 指定）" >&2
	exit 1
fi
if [ ! -d "$SYS" ]; then
	echo "sysroot 不存在: $SYS（可用 SYS 指定）" >&2
	exit 1
fi

# 补丁以反向预演判断是否已应用，重复运行脚本时跳过，首次运行时应用。
if ! patch -p1 -d "$SRC" -R --dry-run -s < "$patch_file" >/dev/null 2>&1; then
	patch -p1 -d "$SRC" < "$patch_file"
fi

cd "$SRC"

if [ ! -f config.status ]; then
	PKG_CONFIG_LIBDIR="$SYS/usr/lib/pkgconfig:$SYS/usr/share/pkgconfig" \
	PKG_CONFIG_SYSROOT_DIR="$SYS" \
	CPPFLAGS="-I$SYS/usr/include" \
	CFLAGS="--sysroot=$SYS -I$SYS/usr/include -O2" \
	LDFLAGS="--sysroot=$SYS -L$SYS/usr/lib -L$SYS/lib" \
	./configure --host=aarch64-linux-gnu --build=x86_64-pc-linux-gnu \
	  --prefix=/usr --sysconfdir=/etc --localstatedir=/var \
	  --runstatedir=/run --libexecdir=/usr/lib --libdir=/usr/lib \
	  --disable-tools --disable-monitor --disable-cups --disable-obex \
	  --with-udevdir=/usr/lib/udev \
	  --with-dbusconfdir=/usr/share/dbus-1 \
	  --with-dbussystembusdir=/usr/share/dbus-1/system-services \
	  --with-dbussessionbusdir=/usr/share/dbus-1/services \
	  --with-systemdsystemunitdir=/usr/lib/systemd/system
fi

make -j"$(nproc)"
aarch64-linux-gnu-strip src/bluetoothd -o bluetoothd
