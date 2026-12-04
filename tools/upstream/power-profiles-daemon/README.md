# power-profiles-daemon 的 qcom-cpufreq-hw 驱动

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

CPU 上限按 `scaling_available_frequencies` 向下取档，GPU 上限按
`available_frequencies` 向下取档。下限保持硬件最低频，避免界面失去响应。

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

从主机执行部署脚本，脚本推送驱动源码与 `tools/device/ppd-qcom/` 下的
systemd drop-in、pacman hook，并在设备上编译安装：

```bash
tools/host/ppd-qcom-deploy.sh
```

首次部署时，脚本把设备上的 `/root/ppd-src` 复制到 `/usr/src/loaf-ppd`，
随后每次部署用本目录的 `ppd-driver-qcom.c`、`ppd-driver-qcom.h` 覆盖
源码树中的副本。自编译二进制安装到
`/usr/local/libexec/loaf/power-profiles-daemon`，systemd drop-in 覆盖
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

KDE 侧通过 PowerDevil 的电源模式动作调用同一套接口：

```bash
sudo -u <用户名> XDG_RUNTIME_DIR=/run/user/<uid> busctl --user call \
  org.kde.Solid.PowerManagement \
  /org/kde/Solid/PowerManagement/Actions/PowerProfile \
  org.kde.Solid.PowerManagement.Actions.PowerProfile profileChoices
```
