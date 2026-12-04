# tools 目录约定

更新时间：2026-11-13 18:37 +08:00

本目录收录启动、调试与设备配置所需的脚本和源文件，按运行位置与用途划分。

| 目录 | 内容 |
|:--|:--|
| `host/` | 主机侧启动、日志、控制台与固件数据处理脚本，以及主机网络配置 |
| `device/` | 在设备上运行的程序与脚本 |
| `sd-rootfs/` | 部署到 SD 根文件系统的 systemd、udev、NetworkManager 与网络配置源文件 |
| `fit/` | FIT 镜像描述文件 |
| `upstream/` | 针对上游软件包的补丁与扩展模块，每个子目录保留独立说明 |

`sd-rootfs/` 中的文件按设备上的目标路径命名，部署步骤见对应主题文档。`upstream/` 下的模块需要自行编译或合入上游源码，构建方式见各子目录的 `README.md`。`device/` 下的 C 程序构建方式见 `device/README.md`。

## 通用工具

| 工具 | 用途 |
|:--|:--|
| `host/boot-linux.sh [--wait] [fit]` | 从 U-Boot 启动 FIT；`--wait` 启动后通过 USB 控制台上报设备地址 |
| `host/android-image.py boot\|dtbo <镜像> <输出目录>` | 拆分 Android boot image（v0 至 v2）与 DTBO 镜像 |
| `host/check-docs-links.py [--root 目录]` | 检查 Markdown 相对链接指向的目标是否存在 |
| `host/usb-console.py` | 通过 USB ACM 控制台执行命令并取回输出 |
| `host/lib.sh` | 设备锁、等待 fastboot 与 SSH、读取设备地址的公共函数，供其他脚本 source |
| `device/regdump.c` | 通过 `/dev/mem` 读写 32 位 MMIO 寄存器 |
| `device/drm-refresh.c` | 测量当前刷新率，或切换到指定刷新率的模式并复核 |
