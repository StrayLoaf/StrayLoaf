#!/bin/bash
set -euo pipefail

script_dir=$(cd "$(dirname "$0")" && pwd)
user=${1:?指定桌面用户名}
uid=$(id -u "$user")

if [ "$(id -u)" -ne 0 ]; then
	echo "需要 root 权限安装到 /usr 与 /etc/systemd/user" >&2
	exit 1
fi

# KCM 在设备上就地编译，缺少构建组件时直接终止。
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

# 组合键配置由当前用户所有，root 的 dby-powerkeyd 只读；重复安装时保留
# 已有内容。首次创建写入默认绑定：电源+音量下截屏（与 loaf-tabletd 的
# PRESET_KEY_BINDINGS 一致）。目录交给该用户，loaf-tabletd 才能用临时
# 文件加 rename 的方式原子替换配置。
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

# 合盖配置同样归当前用户所有，root 的 loaf-lid 服务只读取。默认熄屏并
# 在 5 分钟无操作后挂起。
if [ ! -e /var/lib/loaf/lid.conf ]; then
	printf '%s\n' \
		'# 保护盖合盖动作，由平板设置写入，loaf-lid 服务读取。' \
		'action=suspend' \
		'delay_minutes=5' >/var/lib/loaf/lid.conf
	chown "$user:$group" /var/lib/loaf/lid.conf
	chmod 644 /var/lib/loaf/lid.conf
fi

# Wi-Fi 地址策略由 root 的 loaf-wifi-mac 服务应用，配置文件归当前用户
# 所有，默认使用驱动每次启动生成的地址。
if [ ! -e /var/lib/loaf/wifi-mac.conf ]; then
	printf '%s\n' \
		'# Wi-Fi 地址策略，由平板设置写入，loaf-wifi-mac 服务读取。' \
		'mode=dynamic' \
		'address=' >/var/lib/loaf/wifi-mac.conf
	chown "$user:$group" /var/lib/loaf/wifi-mac.conf
	chmod 644 /var/lib/loaf/wifi-mac.conf
fi

# 虚拟键盘联动由 loaf-tabletd 自己读写，默认按物理键盘是否存在切换模式。
if [ ! -e /var/lib/loaf/keyboard.conf ]; then
	printf '%s\n' \
		'# 虚拟键盘联动，由平板设置写入，loaf-tabletd 读取。' \
		'linkage=1' >/var/lib/loaf/keyboard.conf
	chown "$user:$group" /var/lib/loaf/keyboard.conf
	chmod 644 /var/lib/loaf/keyboard.conf
fi

# 合盖由 loaf-lid 处理，logind 只发布 LidClosed 状态，不执行动作。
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
# path 单元只负责后续变化，本次安装后立即应用一次当前配置。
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

# 早期版本以外部应用模块接入，条目与内嵌 KCM 重复。
rm -f /usr/local/share/plasma/systemsettings/externalmodules/org.loaf.tablet.settings.desktop
# 早期构建产物带 lib 前缀，与 KCM 的 Id 不一致。
rm -f /usr/lib/qt6/plugins/plasma/kcms/systemsettings/libkcm_loaf_tablet.so

# kcmutils_add_qml_kcm 生成插件与 desktop 文件，QML 打包在插件的 QRC 内。
build_dir=$(mktemp -d)
trap 'rm -rf "$build_dir"' EXIT
cmake -S "$script_dir/kcm" -B "$build_dir" -G Ninja \
	-DCMAKE_BUILD_TYPE=Release \
	-DCMAKE_INSTALL_PREFIX=/usr \
	-DKDE_INSTALL_USE_QT_SYS_PATHS=ON
cmake --build "$build_dir"
cmake --install "$build_dir"

# 直接写入 graphical-session.target 的依赖链接，用户未登录时也能完成启用。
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
	# 新桌面文件需要重建 KDE 服务缓存。
	runuser -u "$user" -- env "${session_env[@]}" kbuildsycoca6 >/dev/null 2>&1 || true
else
	echo "用户会话未运行，服务将在 $user 下次登录时启动"
fi

echo "安装完成：/usr/local/bin/loaf-tablet-settings"
echo "系统设置条目：已连接的设备 → 平板"
echo "服务状态：systemctl --user status loaf-tabletd.service"
