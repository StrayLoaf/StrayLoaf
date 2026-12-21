#!/bin/bash

set -euo pipefail

script_dir=$(cd "$(dirname "$0")" && pwd)

if [ -z "${XDG_RUNTIME_DIR:-}" ] || [ -z "${DBUS_SESSION_BUS_ADDRESS:-}" ]; then
    echo "缺少图形会话环境，请在桌面用户下执行" >&2
    exit 1
fi

kw() {
    kwriteconfig6 --file kwinrc "$@"
}

kw --group Wayland --key InputMethod /usr/share/applications/org.kde.plasma.keyboard.desktop
kw --group Wayland --key VirtualKeyboardMode 1
kw --group Windows --key OverlayVirtualKeyboardOnWindows true

kw --group TouchEdges --key Left applicationlauncher
kw --group TouchEdges --key Right krunner
kw --group TouchEdges --key Bottom showdesktop

kw --group ScreenEdges --key TouchTarget 16

apps="$HOME/.local/share/applications"
mkdir -p "$apps"

write_desktop() {
    local file="$1" name="$2" orientation="$3"
    cat >"$apps/$file" <<EOF
[Desktop Entry]
Type=Application
Name=$name
Exec=/usr/local/bin/loaf-tabletctl rotate $orientation
Icon=object-rotate-left
Terminal=false
Categories=System;
EOF
}

write_desktop loaf-rotate-normal.desktop "切换到横屏" right
write_desktop loaf-rotate-left.desktop "切换到竖屏" normal
write_desktop loaf-rotate-right.desktop "切换到竖屏（反向）" inverted

python3 "$script_dir/loaf-autobrightness-curve.py"

qdbus6 org.kde.KWin /KWin reconfigure 2>/dev/null || true

echo "桌面配置已写入，虚拟键盘与自动亮度曲线在下次登录后启用"
