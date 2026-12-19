# tools 目录约定

更新时间：2026-12-19 15:11 +08:00

本目录收录启动、调试与设备配置所需的脚本和源文件，按运行位置与用途划分。

| 目录 | 内容 |
|:--|:--|
| `host/` | 主机侧脚本与 USB 网络配置，网络配置的安装步骤见 `host/README.md` |
| `device/` | 在设备上运行的程序与脚本，构建与用法见 `device/README.md` |
| `sd-rootfs/` | 部署到 SD 根文件系统的 systemd、udev、NetworkManager 与网络配置源文件 |
| `fit/` | FIT 镜像描述文件 |
| `touch-guide/` | 触摸采样引导应用，构建与用法见 `touch-guide/README.md` |
| `touch-test/` | 触摸输入观察与记录应用，构建与用法见 `touch-test/README.md` |
| `pen-test/` | 手写笔轨迹与压力采集应用及分析脚本，见 `pen-test/README.md` |
| `video-probe/` | 视频解码探针应用，构建与用法见 `video-probe/README.md` |
| `upstream/` | 针对上游软件包的补丁与扩展模块，每个子目录保留独立说明 |

`sd-rootfs/` 中的文件按设备上的目标位置命名，部署步骤见对应主题文档。`upstream/` 下的模块
自行编译或合入上游源码，构建方式见各子目录的 `README.md`。

## 常用脚本

| 工具 | 用途 |
|:--|:--|
| `host/boot-linux.sh [--wait] [fit]` | 从 U-Boot 启动 FIT；`--wait` 启动后通过 USB 控制台上报设备地址 |
| `host/android-image.py boot\|dtbo <镜像> <输出目录>` | 拆分 Android boot image（v0 至 v2）与 DTBO 镜像 |
| `host/check-docs-links.py [--root 目录]` | 检查 Markdown 相对链接指向的目标是否存在 |
| `host/usb-console.py` | 通过 USB ACM 控制台执行命令并取回输出 |
| `host/lib.sh` | 设备锁、等待 fastboot 与 SSH、读取设备地址的公共函数，供其他脚本 source |
| `host/edl-dby.sh <edl 子命令>` | 用设备配套的 Firehose programmer 调用 `edl` |
| `host/hibernate-setup.sh` | 在设备根文件系统上准备休眠 swapfile 并输出 `resume_offset` |
| `host/powerkey-deploy.sh [目标]` | 交叉编译 `device/dby-powerkeyd.c`，推送二进制、服务单元与 logind drop-in |
| `host/ppd-qcom-deploy.sh [目标]` | 推送 `device/ppd-qcom/` 与驱动源码到设备并执行安装 |
| `host/patch-kinds.py [--profile 档位]` | 统计补丁序列的层次分布，判定发布档是否残留诊断补丁 |
| `device/regdump.c` | 通过 `/dev/mem` 读写 32 位 MMIO 寄存器 |
| `device/drm-refresh.c` | 测量当前刷新率，或切换到指定刷新率的模式并复核 |
| `device/cdsp-probe.c` | 验证 CDSP 的 FastRPC 节点、attach 与 DSP capabilities 调用 |

`host/qcom/` 放 Venus 与 CDSP 的码流和固件、ath11k board data、EDK2 与 GPT 的主机侧脚本，
`host/selinux/` 与 `host/windows/` 分别处理 SELinux 策略与 Windows 侧材料。
