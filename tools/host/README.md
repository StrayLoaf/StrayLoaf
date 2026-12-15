# 主机侧网络配置

更新时间：2026-12-15 09:54 +08:00

本文件只说明 `tools/host/` 下的 USB 网络配置。其余主机脚本按用途分组：`tools/README.md`
的脚本表列出常用入口，`qcom/`、`selinux/`、`windows/` 子目录与部署脚本的用法见各自文件
头部注释。

设备 USB gadget 同时提供 ACM 控制台与 ECM 网络。主机侧需要把 ECM 网口固定命名并配置静态地址，
否则每次插拔或更换 USB 端口后都需要手动执行 `nmcli device set ... managed no` 与
`ip addr add`。

## 文件

| 文件 | 安装位置 | 作用 |
|:--|:--|:--|
| `10-loaf-usb0.link` | `/etc/systemd/network/` | 按主机端 MAC `02:11:22:33:44:56` 将网口固定命名为 `loaf-usb0` |
| `loaf-usb0.nmconnection` | `/etc/NetworkManager/system-connections/` | 静态地址 `10.0.0.1/24`，设为非默认路由，关闭 IPv6 |

固定 MAC 由设备侧 `tools/sd-rootfs/dby-console.sh` 中的 gadget 配置提供，两边需要保持一致。

## 安装

```bash
sudo install -m 644 tools/host/10-loaf-usb0.link /etc/systemd/network/10-loaf-usb0.link
sudo install -m 600 -o root -g root tools/host/loaf-usb0.nmconnection \
  /etc/NetworkManager/system-connections/loaf-usb0.nmconnection
sudo udevadm control --reload
sudo udevadm trigger --subsystem-match=net --action=add
sudo nmcli connection reload
sudo nmcli connection up loaf-usb0
```

`loaf-usb0.nmconnection` 的权限为 `600`，NetworkManager 会忽略权限更宽松的文件。

## 验证

```bash
nmcli -t device status | grep loaf-usb0        # connected
ip -4 addr show loaf-usb0                      # 10.0.0.1/24
ping -c 3 10.0.0.2
ssh root@10.0.0.2
```

## 撤销

```bash
sudo nmcli connection down loaf-usb0
sudo rm /etc/NetworkManager/system-connections/loaf-usb0.nmconnection
sudo rm /etc/systemd/network/10-loaf-usb0.link
sudo udevadm control --reload
sudo nmcli connection reload
```

重新插拔 USB 后网口恢复为系统默认命名。
