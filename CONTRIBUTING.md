# 参与贡献

更新时间：2026-12-15 10:05 +08:00

感谢参与这个项目。StrayLoaf 是一套构建工具，按配方为设备产出内核与系统镜像，并把镜像写入
设备、在设备上执行检查项。无论手头有无设备、熟悉哪一部分，都能找到参与的方式。

## 可以参与的工作

| 贡献方式 | 参考经验 | 从哪里开始 |
|:--|:--|:--|
| 实机测试与配方 | 一台受支持的设备 | 按现有配方执行一遍 `bake`、`serve`、`taste`，附日志提交 issue |
| 内核与 HAL 补丁 | 熟悉 C、Linux 内核或 Android HAL | 从 [支持情况](README.md) 里处于实验与计划中的项选择 |
| 脚本与工具 | Python 或 Shell | 阅读 `gloves/` 与 `tools/host/`，从用例入手 |
| 整理文档 | 中文写作 | 修正过期命令，补充 `docs/` 中缺失的字段 |
| 翻译 | 英文或其他语言 | 先提交 issue 确认范围 |
| 代码审查 | 相关子系统经验 | 在 PR 下留言 |

初次参与时，可从修正一条失效的命令、补一条配方字段说明，或在自己机器的固件版本上复测
已有功能做起。

## 第一次贡献

GitHub 的协作方式：在自己的副本里修改，再请求合并。

```bash
# 1. 在 GitHub 页面 Fork 本仓库（https://github.com/StrayLoaf/StrayLoaf），然后克隆自己的副本
git clone https://github.com/<用户名>/StrayLoaf.git
cd StrayLoaf

# 2. 从 main 建立分支，分支名说明用途
git switch -c recipe/dby-w09-touch-calibration

# 3. 修改文件并提交，-s 会追加 Signed-off-by
git add recipe/dby-w09/archlinux/recipe.yaml
git commit -s -m "配方: dby-w09 增加触摸校准占位值"

# 4. 推送到自己的副本
git push origin recipe/dby-w09-touch-calibration
```

推送后到 GitHub 页面提交 Pull Request，写明改动内容、动机与验证方式。

较大的改动宜先在 issue 里商量方案，例如新增设备、改动配方格式、调整加工段的产物布局。
方案一致后再开始实施。

## 提交前的检查

提交前逐项核对以下事项：

- 逐条执行与 CI 相同的检查：`ruff check .`、`ruff format --check .`、`pyright`、
  `shellcheck -x gloves/sandbox.sh`、`shellcheck -s ksh recipe/*/*/shared/vendor/*.sh` 与
  `pytest`。缺少宿主机组件的用例自行跳过，其余全部通过。
- 提交信息采用 `组件: 内容` 格式，正文写明动机与测试方式。
- 每个提交带有 `Signed-off-by` 行（`git commit -s`）。
- 新增文件带 `SPDX-License-Identifier: GPL-3.0-or-later`，派生文件沿用上游标识。
- 日志、截图与配方中的序列号、WLAN MAC 与蓝牙地址，提交前先换成占位值。
- 厂商固件、分区镜像与校准数据留在本地，仓库只记来源与校验值。

## 代码与文档规范

### 提交信息

格式为 `组件: 内容`，组件沿用现有提交里的写法：

```
配方: dby-w09 增加触摸校准占位值
oven: 修正 super 成员的舍入
用例: 覆盖带标签的 ext4
文档: 补充每机占位值的写法
```

正文写明改动原因、测试环境与验证方式。参考 `git log` 中的现有条目。

### 配方

- 新设备放在 `recipe/<设备>/` 下，每份配方对应一台设备上的一个系统。
- 共享材料（补丁、设备树、清单与配置）放在某个系统配方目录下的 `shared/`，例如
  `recipe/dby-w09/aosp16/shared/`。配方显式写出路径：同目录内写 `shared/...`，跨配方
  写 `../aosp16/shared/...`。
- 每台设备存在差异的数值写成占位值，并在 `inputs.placeholders` 下声明键、占位值与落点文件。
- 材料条目写明来源与校验值：`hash` 用于单文件，`tree` 用于整目录。

### 代码

- Python 代码用 `ruff check` 与 `pyright` 检查，新增文件再用 `ruff format` 格式化。
- Shell 脚本用 `shellcheck` 检查，退出码与临时目录的处理沿用现有脚本的写法。
- 注释使用中文，术语保留英文；注释解释选型与权衡，避免复述代码。
- 出错就在发生处抛出，异常到命令行入口统一转换成提示与退出码。

### 文档

- 使用中文，容易混淆的术语首次出现时附英文原文。
- 命令保持可复制，文件位置相对仓库根目录。
- 更新时间写在标题后、正文前 10 行内，精确到分钟，时区为 UTC+8。
- 改动命令或配方字段后，同时检查引用该内容的文档。

## 实机测试与设备安全

烧写镜像会影响设备能否启动。提交这类改动时，建议在 PR 描述里写明：

- 测试机器的型号与固件版本；
- 测试过的启动方式与写入的分区；
- 回滚步骤与验证结果。

`serve --dry-run` 先看一遍写入计划，`taste` 按配方的检查项核对运行状态。测试内核或设备树的
改动时，可以先把镜像写到暂存分区，从内存启动确认无误后再写正式分区。最坏的情况经 EDL
写入 `misc` 与恢复分区，回退原厂 recovery 的步骤见
[Skyward](docs/DBY-W09/skyward.md) 的「回退原厂 recovery」段；通道的选取与覆写见
[命令行](docs/cli.md) 的 `serve` 段。

## 如何提交 issue

报告附上以下信息，便于定位问题：

- 设备型号与固件版本；
- 配方全名，例如 `dby-w09/archlinux`；
- 执行过的命令与完整的错误输出；
- 对应的 `out/oven/<配方>/<阶段>/crumb.json`，其中记有输入、工具版本与失败原因；
- 修改过的配方、补丁或脚本。

提问同样属于贡献。描述清楚现象与已经尝试过的操作，维护者更容易给出可执行的下一步。

## 许可证与签名

- 本项目原创的代码、脚本、文档与配方采用 `GPL-3.0-or-later`，全文见根目录 `LICENSE`。
- `recipe/` 下的派生文件沿用上游许可证：内核实现补丁与设备树为 `GPL-2.0-only`，
  U-Boot 补丁为 `GPL-2.0-or-later`，EDK2 补丁中部分文件为 `BSD-2-Clause-Patent`，
  Skyward 补丁为 `AGPL-3.0-or-later`。
- 覆盖包、HAL 与 `tools/upstream/` 的上游代码沿用各自许可证，清单见
  `ACKNOWLEDGEMENTS.md` 与各目录的说明。
- `recipe/dby-w09/aosp16/shared/hals/ssc/third_party/` 中的 protobuf-c 沿用其 `BSD-2-Clause`，
  全文在该目录的 `LICENSE`。
- 提交时带有 `Signed-off-by`，表示提交者有权按对应许可证提交这段代码，并且来源真实。
- 引用其他项目的代码或补丁时，注明来源与许可证。

## 沟通与响应

- 讨论留在 issue 与 PR 中，方便后来者检索。
- issue 与 PR 使用中文或英文皆可，维护者按所用语言回复。
- 维护者大多利用业余时间处理，回复可能慢一些；若超过两周仍无回应，欢迎再次提醒。
- 合并请求若被关闭，可在 PR 里询问具体原因，欢迎拆分后重新提交。

## 行为准则

- 请认真对待他人的发言，讨论围绕技术内容展开。
- 欢迎各类问题，回答时给出可执行的下一步与参考资料。
- 发言是自由的，同时也请留意讨论氛围，避免人身攻击。
- 对文档或代码的批评，可附上具体位置与理由，便于对方修改。

## 致谢

感谢每一位提交 PR、报告问题或参与测试的朋友。
