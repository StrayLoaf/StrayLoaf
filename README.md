# StrayLoaf

StrayLoaf 是一套镜像构建工具，按配方为设备产出内核与系统镜像，并把镜像写入设备、在设备上执行检查项。

项目处于早期开发阶段，接口、配方与文档仍会调整，升级前宜核对变更记录。更多发行版与设备
支持将随版本逐步补齐，敬请期待并关注后续版本。问题与建议请提交到
[GitHub issue](https://github.com/StrayLoaf/StrayLoaf/issues)，报告要点参见
[CONTRIBUTING.md](CONTRIBUTING.md)。

目前支持的设备：

| 设备 | 型号 | 类型 | 发行版 | 状态 |
|:--|:--|:--|:--|:--|
| 华为 MatePad 11 2021 | DBY-W09 | Android GKI | ACK 6.18 | 可用 |
| | | Android GSI | AOSP 16 | 可用 |
| | | Android GSI | AOSP 17 | 实验 |
| | | Android GSI | HyperOS 4  | 实验 |
| | | Android GSI | One UI 8 | 实验|
| | | Linux Mainline | Arch Linux（KDE Plasma）7.3 | 可用 |
| | | Recovery | Skyward 0.6.1 | 实验 |

## 设备文档

- [AOSP 16 QPR2（DBY-W09）](docs/DBY-W09/AOSP16-QPR2.md)：支持情况、使用方法与常见问题
- [Skyward（DBY-W09）](docs/DBY-W09/skyward.md)：recovery 链的四份分区、复用 ACK 6.18 内核的模块与固件、构建与升级上游

配方字段 [docs/recipe.md](docs/recipe.md)，
加工段 [docs/oven.md](docs/oven.md)，
命令与退出码 [docs/cli.md](docs/cli.md)。

## 快速开始

```bash
git clone https://github.com/StrayLoaf/StrayLoaf
cd StrayLoaf
uv tool install --editable .   # 装出 gloves 命令

gloves fetch dby-w09/archlinux      # 同步源码，补齐设备材料
gloves bake dby-w09/archlinux       # 产出镜像包
gloves list                         # 列出已产出的包
gloves verify <loaf_id>             # 重算哈希并与记录对照
gloves serve <loaf_id> --dry-run    # 打印烧写计划
gloves taste <loaf_id>              # 在设备上执行检查项
gloves console                      # 先打开串口再上电/复位，设备自动进入串口 Shell
gloves console --exec "dh -p UsbAcmSerialDxe"
                                    # 执行一条命令并取回输出与退出码
```

`bake --stage` 只执行到指定阶段，`bake --resume` 复用输入未变的结果。

配方中留有每机占位值，例如蓝牙控制器地址。数值可由 `--answer` 给出，交互式终端上会先提示再询问：

```bash
gloves bake dby-w09/archlinux --answer 'bd-address=02 00 00 00 00 01'
```

仓库根默认为当前目录，也可由环境变量 `STRAYLOAF_ROOT` 或 `-r/--root` 指定。

## 依赖

- Python 3.14 与 [uv](https://docs.astral.sh/uv/)
- 宿主机工具：`git`、`make`、`mkimage`、`mkfs.ext4`、`mkfs.f2fs`、`mkfs.vfat`、`mtools`、
  `aria2`（可选）、`openssl`、`e2fsprogs`、`dosfstools`、`erofs-utils`、
  `android-sdk-libsparse-utils`、`uidmap`、`qemu-user-static`、`bsdtar`

开烤前按配方与阶段核对一遍，缺件一次列全。

## 仓库结构

```
recipe/          配方与设备共用材料
tools/host/      主机侧脚本，由配方的材料步骤调用
gloves/          命令行入口与共享基础设施
oven/            加工段
docs/            配方字段、加工段、命令行与设备说明
tests/           单元与集成用例
```

一台设备可以并存多份配方，配方位于 `recipe/<设备>/<系统>/recipe.yaml`。

## 参与贡献

欢迎提交 issue 与 PR。测试报告、配方、文档与脚本改动皆有帮助；手头没有设备时，用例、脚本
与代码审查同样可以参与。具体约定见 [CONTRIBUTING.md](CONTRIBUTING.md)。

## 免责声明

StrayLoaf 会写入设备分区并替换系统镜像。刷写过程存在风险，可能导致设备开机失败、数据
丢失或保修失效。请在操作前确认步骤并完成备份。

本软件按原样提供，作者与贡献者免于承担因使用本软件产生的任何直接或间接损失，使用者需
自行评估并承担风险。部分配方源自上游社区成果，其可用性与兼容性由上游决定。

## 许可证

- 本项目原创的代码、脚本、文档与配方采用 `GPL-3.0-or-later`，全文见根目录 `LICENSE`。
- `recipe/` 下的派生文件沿用上游许可证：内核实现补丁与设备树为 `GPL-2.0-only`，
  U-Boot 补丁为 `GPL-2.0-or-later`，Skyward 的补丁为 `AGPL-3.0-or-later`。
- `recipe/dby-w09/aosp16/shared/hals/ssc/third_party/` 收有 protobuf-c，沿用其
  `BSD-2-Clause`，版权与全文见该目录的 `LICENSE`。
- 分发的第三方组件与各自的许可证见 `ACKNOWLEDGEMENTS.md`；各 HAL 的组合许可证见
  `recipe/dby-w09/aosp16/shared/hals/README.md`。

## 致谢

本项目的配方建立在 Linux 内核、U-Boot、linux-firmware、AOSP 与 Arch Linux ARM 的工作之上，
设备侧实现参考了 postmarketOS、linux-msm、freedreno 与 gaokun3-dev 社区的经验。
视频硬解的 Codec2 组件移植了 gaokun3-dev 的 v4l2_codec2 补丁。

感谢 protobuf-c、liblp、avbtool 与 soong 的项目与维护者。

StrayLoaf 建立在这些工作之上，在此一并致谢。
具体内容可以参考 `ACKNOWLEDGEMENTS.md`。

版本：0.0.1

记录时间：2026-12-05 22:47 +08:00
