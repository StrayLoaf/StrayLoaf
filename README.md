# StrayLoaf

更新时间：2026-12-24 19:36 +08:00

StrayLoaf 按配方构建并交付多种设备载荷，覆盖引导固件、Android GSI、Linux 根文件系统与 recovery；工具提供材料同步、镜像校验、EDL 与 fastboot 写入、adb 与 SSH 检查以及串口控制台。

项目处于早期开发阶段，接口、配方与文档可能调整，升级前请核对变更记录。更多发行版与设备支持将在后续版本补充。问题与建议请提交到 [GitHub issue](https://github.com/StrayLoaf/StrayLoaf/issues)，报告要点参见 [CONTRIBUTING.md](CONTRIBUTING.md)。

## 支持设备

| 设备 | 型号 | 类型 | 发行版 | 状态 |
|:--|:--|:--|:--|:--|
| 华为 MatePad 11 2021 | DBY-W09 | 引导固件 | EDK2 2026.03 | 可用 |
| | | Android GSI | AOSP 16 | 可用 |
| | | Android GSI | AOSP 17 | 可用 |
| | | Android GSI | AOSP 18 | 实验 |
| | | Android GSI | Pixel Tablet Android 17（MysticGSI） | 可用 |
| | | Android GSI | HyperOS 4（Android 17） | 实验 |
| | | Android GSI | One UI 8（Android 16） | 实验 |
| | | Linux Mainline | Arch Linux（Linux 7.3） | 可用 |
| | | Recovery | Skyward 0.6.1 | 实验 |
| | | 引导验证 | Windows on ARM | 实验 |

各 Android 系统按代次采用 ACK 6.18 或 ACK 7.3 内核。各镜像包含专用适配，详情见 [设备总览（DBY-W09）](docs/DBY-W09/README.md)。

![Pixel Tablet 多窗口界面](gallery/Pixel/Mulitwindows.png)

## 文档

- [设备总览（DBY-W09）](docs/DBY-W09/README.md)：设备情况、硬件功能与系统支持情况
- [GSI（DBY-W09）](docs/DBY-W09/GSI/README.md)：材料、构建、写入、验收与常见问题
- [AOSP 16（DBY-W09）](docs/DBY-W09/GSI/AOSP16.md)：版本信息与配方差异
- [AOSP 17（DBY-W09）](docs/DBY-W09/GSI/AOSP17.md)：版本信息与配方差异
- [Pixel Tablet Android 17（DBY-W09）](docs/DBY-W09/GSI/PixelTablet.md)：版本信息与配方差异
- [Skyward（DBY-W09）](docs/DBY-W09/skyward.md)：recovery 分区载荷、构建与升级
- [参考分区表（DBY-W09）](docs/DBY-W09/partition-table.md)：六个 LUN 的 GPT 条目、偏移、容量与用途
- [配方字段](docs/recipe.md)、[加工段](docs/oven.md)、[命令行与退出码](docs/cli.md)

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
gloves console                      # 打开串口 Shell
gloves console --exec <命令>        # 执行一条命令并取回输出与退出码
```

`bake --stage` 只执行到指定阶段，`bake --resume` 复用输入未变的结果。配方中的每机占位值可由 `--answer` 给出，交互式终端上会先提示再询问：

```bash
gloves bake dby-w09/archlinux --answer bd-address=<蓝牙地址>
```

仓库根缺省采用当前目录，也可由环境变量 `STRAYLOAF_ROOT` 或 `-r/--root` 指定。

## 依赖

- Python 3.14 与 [uv](https://docs.astral.sh/uv/)
- C、Rust 交叉编译工具链与 Android 打包工具
- 文件系统、压缩、镜像与固件工具
- EDL、adb、fastboot 与串口工具

具体依赖由配方声明，开烤前一次列出缺失项。

## 仓库结构

```
recipe/          配方与设备共用材料
tools/           主机侧脚本、设备侧程序与根文件系统配置，详见 tools/README.md
gloves/          命令行入口与共享基础设施
oven/            加工段
docs/            配方字段、加工段、命令行与设备说明
tests/           单元与集成用例
```

一台设备可并存多份配方，配方位于 `recipe/<设备>/<系统>/recipe.yaml`。

## 参与贡献

欢迎提交 issue 与 PR；测试报告、配方、文档与脚本改动皆有帮助。缺少设备时，用例、脚本与代码审查同样可以参与；具体约定见 [CONTRIBUTING.md](CONTRIBUTING.md)。

## 免责声明

StrayLoaf 会写入设备分区并替换系统镜像，存在开机失败、数据丢失与保修失效风险。操作前请确认步骤并完成备份。

本软件按原样提供，作者与贡献者免于承担因使用本软件产生的任何直接或间接损失，使用者需自行评估并承担风险。部分配方源自上游社区成果，其可用性与兼容性由上游决定。

## 许可证

- 本项目原创的代码、脚本、文档与配方采用 `GPL-3.0-or-later`，全文见根目录 `LICENSE`。
- `recipe/` 下的派生文件沿用上游许可证：内核实现补丁与设备树采用 `GPL-2.0-only`，U-Boot 补丁采用 `GPL-2.0-or-later`，EDK2 补丁中部分文件采用 `BSD-2-Clause-Patent`，Skyward 补丁采用 `AGPL-3.0-or-later`。
- `recipe/dby-w09/StaryLoaf-HAL/hal/sensors/src/third_party/` 收录 protobuf-c，沿用 `BSD-2-Clause`，版权与全文见该目录 `LICENSE`。
- 分发的第三方组件与各自许可证见 `ACKNOWLEDGEMENTS.md`；`recipe/` 下各单元的组合许可证见该目录文件头与 `ACKNOWLEDGEMENTS.md`。

## 致谢

本项目的配方建立在 Linux 内核、U-Boot、linux-firmware、AOSP 与 Arch Linux ARM 的工作之上；设备侧实现参考 postmarketOS、linux-msm、freedreno 与 gaokun3-dev 社区经验；视频硬解的 Codec2 组件移植 gaokun3-dev 的 v4l2_codec2 补丁。

感谢 protobuf-c、liblp、avbtool 与 soong 的项目与维护者。详见 `ACKNOWLEDGEMENTS.md`。

感谢 GitHub 用户 [@LCX555666](https://github.com/LCX555666) 在 Type-C 全功能支持与 PD 充电修复上的贡献。

版本：0.0.4
