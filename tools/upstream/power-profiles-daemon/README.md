# power-profiles-daemon 的 qcom-cpufreq-hw 驱动

更新时间：2026-12-15 09:53 +08:00

DBY-W09 的 CPU 由 `qcom-cpufreq-hw` 调节。该驱动没有 energy performance
preference 接口，上游 power-profiles-daemon 也没有对应的 CPU 驱动，因此
KDE 的电源模式只能显示，切换后没有任何硬件动作。

本项目为 power-profiles-daemon 增加 `qcom` CPU 驱动，并同时限制 Adreno
devfreq 的频率范围。KDE PowerDevil 通过
`org.freedesktop.UPower.PowerProfiles` 调用该驱动。

## 档位对应关系

| Profile | CPU governor | CPU 上限 | GPU min/max |
|:--|:--|:--|:--|
| performance | `performance` | 各 cluster 最高频 | 587 / 587 MHz |
| balanced | `schedutil` | 各 cluster 最高频 | 305 / 587 MHz |
| power-saver | `schedutil` | 最高频的 60% | 305 / 400 MHz |

CPU 上限：`performance` 与 `balanced` 使用各 cluster 的 `cpuinfo_max_freq`，
`power-saver` 按 `scaling_available_frequencies` 从 60% 上限向下选择档位。
CPU 下限：`balanced` 与 `power-saver` 使用硬件最低频，`performance` 把
`scaling_min_freq` 与 `scaling_max_freq` 一起设为最高频。GPU 上限：
`performance` 与 `balanced` 直接使用 `available_frequencies` 的最高值，
`power-saver` 按 70% 上限向下选择档位；GPU 下限在 `balanced` 与
`power-saver` 保持硬件最低频，`performance` 把 min 与 max 一起固定为最高频。

## 源码版本

驱动基于 power-profiles-daemon 提交 `1a151cc`（2026-10-08）编写：

```
https://gitlab.freedesktop.org/upower/power-profiles-daemon.git
```

仓库中的文件：

| 文件 | 用途 |
|:--|:--|
| `ppd-driver-qcom.c` | CPU 与 GPU 档位驱动 |
| `ppd-driver-qcom.h` | 类型声明 |
| `integration.patch` | 把新驱动加入 meson 构建与驱动列表 |

## 编译与部署

设备需要 `gcc`、`meson`、`ninja`、`glib2`（提供 `glib-mkenums`）
与 `python-gobject`（提供 `powerprofilesctl`）。

首次部署前，设备上需要一份与已装包版本对应的源码树，`install.sh` 从
`/root/ppd-src` 复制到 `/usr/src/loaf-ppd`。用
`pacman -Q power-profiles-daemon` 读取包版本，从上游仓库检出同名 tag 后放到
`/root/ppd-src`；`/usr/src/loaf-ppd` 与 `/root/ppd-src` 都没有 `meson.build` 时，
`install.sh` 报出 `缺少源码树` 并退出。

从主机执行部署脚本，脚本推送驱动源码与 `tools/device/ppd-qcom/` 下的
systemd drop-in、pacman hook，并在设备上编译安装：

```bash
tools/host/ppd-qcom-deploy.sh
```

脚本在首次部署时初始化源码树，随后每次部署用本目录的
`ppd-driver-qcom.c`、`ppd-driver-qcom.h` 覆盖源码树中的副本。自编译二进制
安装到 `/usr/local/libexec/loaf/power-profiles-daemon`，systemd drop-in 覆盖
`ExecStart`；`/usr/lib/power-profiles-daemon` 保持发行包原件。

## 包更新

`/etc/pacman.d/hooks/50-ppd-qcom.hook` 在 `power-profiles-daemon`
包更新后执行 `/usr/local/libexec/loaf/ppd-qcom-rebuild.sh`。脚本用
`/usr/src/loaf-ppd` 重新编译并安装，随后重启服务；编译失败时保留上一份
二进制，状态写入 `/var/lib/loaf/ppd-qcom.state`，日志位于
`/var/log/loaf-ppd-rebuild.log`。

包版本与源码版本存在差异时，重建脚本在 pacman 输出中提示。此时在主机
取得对应版本的源码，合入本目录的驱动与 `integration.patch`，同步到
`/usr/src/loaf-ppd` 后重新运行部署脚本。

手动重建：

```bash
/usr/local/libexec/loaf/ppd-qcom-rebuild.sh
```

## 验证

```bash
powerprofilesctl list
busctl get-property org.freedesktop.UPower.PowerProfiles \
  /org/freedesktop/UPower/PowerProfiles \
  org.freedesktop.UPower.PowerProfiles ActiveProfile
busctl set-property org.freedesktop.UPower.PowerProfiles \
  /org/freedesktop/UPower/PowerProfiles \
  org.freedesktop.UPower.PowerProfiles ActiveProfile s power-saver
```

KDE 侧通过 PowerDevil 的电源模式动作调用同一套接口。`user` 换成设备上的
普通用户名（配方缺省为 `stray`）：

```bash
user=stray
sudo -u "$user" XDG_RUNTIME_DIR="/run/user/$(id -u "$user")" busctl --user call \
  org.kde.Solid.PowerManagement \
  /org/kde/Solid/PowerManagement/Actions/PowerProfile \
  org.kde.Solid.PowerManagement.Actions.PowerProfile profileChoices
```
