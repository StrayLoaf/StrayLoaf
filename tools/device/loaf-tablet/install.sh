#!/bin/bash
set -euo pipefail

script_dir=$(cd "$(dirname "$0")" && pwd)
user=${1:-${SUDO_USER:-$(id -un)}}
uid=$(id -u "$user")

if [ "$(id -u)" -ne 0 ]; then
	echo "需要 root 权限安装到 /usr 与 /etc/systemd/user" >&2
	exit 1
fi

for tool in cmake ninja; do
	command -v "$tool" >/dev/null || {
		echo "缺少 $tool，请先安装" >&2
		exit 1
	}
done
if [ ! -d /usr/share/ECM ]; then
	echo "缺少 extra-cmake-modules，请先安装" >&2
	exit 1
fi

group=$(id -gn "$user")
install -d -m 755 -o "$user" -g "$group" /var/lib/loaf
if [ ! -e /var/lib/loaf/powerkey.conf ]; then
	printf '%s\n' \
		'# 电源键组合动作，由平板设置写入。空值表示不响应。' \
		'combo_volume_down=spectacle -b -f' \
		'combo_volume_up=' >/var/lib/loaf/powerkey.conf
	chown "$user:$group" /var/lib/loaf/powerkey.conf
	chmod 644 /var/lib/loaf/powerkey.conf
fi

if [ ! -e /var/lib/loaf/lid.conf ]; then
	printf '%s\n' \
		'# 保护盖合盖动作，由平板设置写入，loaf-lid 服务读取。' \
		'action=suspend' \
		'delay_minutes=5' >/var/lib/loaf/lid.conf
	chown "$user:$group" /var/lib/loaf/lid.conf
	chmod 644 /var/lib/loaf/lid.conf
fi

if [ ! -e /var/lib/loaf/wifi-mac.conf ]; then
	printf '%s\n' \
		'# Wi-Fi 地址策略，由平板设置写入，loaf-wifi-mac 服务读取。' \
		'mode=dynamic' \
		'address=' >/var/lib/loaf/wifi-mac.conf
	chown "$user:$group" /var/lib/loaf/wifi-mac.conf
	chmod 644 /var/lib/loaf/wifi-mac.conf
fi

if [ ! -e /var/lib/loaf/keyboard.conf ]; then
	printf '%s\n' \
		'# 虚拟键盘联动，由平板设置写入，loaf-tabletd 读取。' \
		'linkage=1' >/var/lib/loaf/keyboard.conf
	chown "$user:$group" /var/lib/loaf/keyboard.conf
	chmod 644 /var/lib/loaf/keyboard.conf
fi

install -Dm644 "$script_dir/20-loaf-lid-logind.conf" \
	/etc/systemd/logind.conf.d/20-loaf-lid.conf
install -Dm755 "$script_dir/loaf-lid" /usr/local/libexec/loaf-lid
install -Dm644 "$script_dir/loaf-lid.service" /etc/systemd/system/loaf-lid.service
install -Dm755 "$script_dir/loaf-wifi-mac" /usr/local/libexec/loaf-wifi-mac
install -Dm644 "$script_dir/loaf-wifi-mac.service" \
	/etc/systemd/system/loaf-wifi-mac.service
install -Dm644 "$script_dir/loaf-wifi-mac.path" \
	/etc/systemd/system/loaf-wifi-mac.path
systemctl daemon-reload
systemctl enable --now loaf-lid.service
systemctl enable loaf-wifi-mac.service
systemctl enable --now loaf-wifi-mac.path
systemctl start loaf-wifi-mac.service

install -Dm755 "$script_dir/loaf-tabletd" /usr/local/libexec/loaf-tabletd
install -Dm755 "$script_dir/loaf-tablet-notify" /usr/local/libexec/loaf-tablet-notify
install -Dm755 "$script_dir/loaf-tablet-settings" /usr/local/bin/loaf-tablet-settings
install -Dm755 "$script_dir/loaf-tabletctl" /usr/local/bin/loaf-tabletctl
install -Dm644 "$script_dir/main.qml" /usr/local/share/loaf-tablet-settings/main.qml
install -Dm644 "$script_dir/kcm/ui/TabletSettingsView.qml" \
	/usr/local/share/loaf-tablet-settings/TabletSettingsView.qml
install -Dm644 "$script_dir/org.loaf.tablet.settings.desktop" \
	/usr/local/share/applications/org.loaf.tablet.settings.desktop
install -Dm644 "$script_dir/settings-hardware-tablet.desktop" \
	/usr/local/share/systemsettings/categories/settings-hardware-tablet.desktop
install -Dm644 "$script_dir/loaf-tabletd.service" /etc/systemd/user/loaf-tabletd.service
install -Dm644 "$script_dir/loaf-tablet-notify.service" \
	/etc/systemd/user/loaf-tablet-notify.service

rm -f /usr/local/share/plasma/systemsettings/externalmodules/org.loaf.tablet.settings.desktop
rm -f /usr/lib/qt6/plugins/plasma/kcms/systemsettings/libkcm_loaf_tablet.so

build_dir=$(mktemp -d)
trap 'rm -rf "$build_dir"' EXIT
cmake -S "$script_dir/kcm" -B "$build_dir" -G Ninja \
	-DCMAKE_BUILD_TYPE=Release \
	-DCMAKE_INSTALL_PREFIX=/usr \
	-DKDE_INSTALL_USE_QT_SYS_PATHS=ON
cmake --build "$build_dir"
cmake --install "$build_dir"

home=$(getent passwd "$user" | cut -d: -f6)
wants_dir="$home/.config/systemd/user/graphical-session.target.wants"
install -d -o "$user" -g "$group" "$wants_dir"
for unit in loaf-tabletd.service loaf-tablet-notify.service; do
	ln -sfn "/etc/systemd/user/$unit" "$wants_dir/$unit"
done

session_env=(XDG_RUNTIME_DIR="/run/user/$uid"
	DBUS_SESSION_BUS_ADDRESS="unix:path=/run/user/$uid/bus")

if [ -S "/run/user/$uid/bus" ]; then
	runuser -u "$user" -- env "${session_env[@]}" systemctl --user daemon-reload
	runuser -u "$user" -- env "${session_env[@]}" systemctl --user restart loaf-tabletd.service
	runuser -u "$user" -- env "${session_env[@]}" systemctl --user restart loaf-tablet-notify.service
	runuser -u "$user" -- env "${session_env[@]}" kbuildsycoca6 >/dev/null 2>&1 || true
else
	echo "用户会话未运行，服务将在 $user 下次登录时启动"
fi

echo "安装完成：/usr/local/bin/loaf-tablet-settings"
echo "系统设置条目：已连接的设备 → 平板"
echo "服务状态：systemctl --user status loaf-tabletd.service"
