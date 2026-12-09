# 命令行

```
gloves <operation> [...options]
```

全局选项：`-r/--root <dir>` 指定仓库根目录（缺省为 `STRAYLOAF_ROOT` 或当前目录），
`--color auto|always|never`，`-q/--quiet`，`-v/--verbose`，`-V/--version`。`-v` 输出调试
细节，并在烘烤结束时打印阶段度量表。

不带操作运行 `gloves` 时打印自我介绍：版本、用途、仓库位置、已有配方与产物概况、操作
清单与常用命令，退出码为 0。操作名打错时提示最接近的一个。

## fetch

```
gloves fetch <recipe> [--force] [--allow-unpinned] [--material <key=path>]...
                       [--hal source|prebuilt]
```

按配方同步 ingredient，并从 pantry 补齐二进制材料。`--force` 忽略已有材料重新同步；
`--allow-unpinned` 放行未声明 `sha256` 或 `hash` 的 tarball 来源（滚动归档），该次同步的
内容跳过校验；`--material` 预置材料路径，缺省时在终端询问。

## bake

```
gloves bake <recipe> [--resume] [-j <n>] [--stage <stage>] [--dry-run]
                     [--answer <key=value>]... [--passwords <file>]
                     [--hal source|prebuilt]
```

驱动 oven 执行完整的加工段。`--resume` 按阶段 crumb 复用输入未变的结果；`--stage` 只执行到
`prepare`、`mix`、`bake` 或 `pack`；`--dry-run` 打印阶段检查点、每机占位值、切片计划、宿主
依赖与磁盘空间估算后退出；`--answer` 预置交互项与每机占位值，`--passwords` 提供
`账号:crypt哈希` 文件。

``--no-cache`` 本轮不注入配方声明的编译缓存，用于核对编译差异；开关与命中数照常写进 mix 的
crumb。缓存本体在仓库根的 `cache/ccache/`，上限与压缩写在其中的 `ccache.conf`。

带上 `-v/--verbose` 时，开烤结束多打一张阶段度量表：每个阶段的用时、CPU 占用核数、进程树
读写字节与阶段目录的实占增量，各阶段均复用时不列数字。mix 另外按用时降序列出本轮最慢的
五个单元与各自的编译缓存命中数。

阶段度量总是采集并写进 `out/oven/<设备>/<系统>/<阶段>/crumb.json` 的 `metrics` 字段，单元
用时写进 `mix/units.json` 的 `elapsed_s`，与 `-v` 开关无关。读这些数字时记得三条口径：CPU
时间取自 `getrusage`，覆盖全部子进程，是精确的一项；读写字节按 0.5 秒一次采样本进程的进程
树，`/proc/<pid>/io` 的计数器随进程退出消失，存活期短于采样间隔的进程漏记；`rchar` 与
`wchar` 是逻辑字节，`read_bytes` 与 `write_bytes` 是块层字节，经 iSCSI 或 NFS 挂载的原料树
只在逻辑字节里出现。

## list

```
gloves list
```

列出已产出的 loaf：`loaf_id`、配方、片数、标称尺寸、实占字节与构建时间。只读 crumb 与 stat，
不重算哈希。

## verify

```
gloves verify <loaf>
```

重算 payload 哈希并与 crumb 对照；声明了 `stamp` 段的 loaf 连同印章一起核对。

## prune

```
gloves prune [-k <n>] [--dry-run]
```

每组配方按构建序号保留最新 `n` 份（缺省 2），其余连同同名归档一起删除。`out/oven` 的阶段
目录保持原样。

## serve

```
gloves serve <loaf> [--channel <name>] [--dry-run]
```

按配方的 `serve` 段展开下发计划：先重算 payload 哈希，再核对通道依赖，加设备锁后逐步下发。
`--channel` 选定 `fastboot` 或 `edl` 一节，配方只声明一节时缺省为它；`--dry-run` 只打印计划。
一次只执行一个通道：写 `super` 经 EDL，启动 FIT 经 fastboot，两者要求设备停在不同模式。

## taste

```
gloves taste <loaf> [--check <name>]... [--dry-run]
```

按配方的 `taste` 段在设备上执行检查项。`--check` 只执行指定项；单项失败不打断后续检查，
退出码按有无失败给出。

## 退出码

| 码 | 含义 |
|:--|:--|
| 0 | 成功 |
| 1 | 预期错误（配方、材料、校验、下发失败） |
| 2 | 命令用法有误 |
| 3 | 功能尚未接入 |
| 130 | 用户中断 |
