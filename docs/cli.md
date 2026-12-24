# 命令行

更新时间：2026-12-24 19:20 +08:00

```
gloves <操作> [...选项]
```

全局选项：`-r/--root <目录>` 指定仓库根目录，缺省采用 `STRAYLOAF_ROOT` 或当前目录；`--color auto|always|never`；`-q/--quiet`；`-v/--verbose`；`-V/--version`。省略操作与选项直接运行时，打印版本、仓库位置、配方与产物概况、操作清单。

## fetch

```
gloves fetch <配方> [--force] [--allow-unpinned] [--material <键=位置>]...
                       [--hal source|prebuilt]
```

按配方同步 ingredient 与 pantry 材料。`--force` 重新同步已有材料；`--allow-unpinned` 放行未声明校验值的滚动归档；`--material` 预置材料位置，缺省时在终端询问。

`--hal` 选择自编 HAL 的构建来源：`source` 作为缺省值，同步单元源码；`prebuilt` 跳过这些单元的源码树与编译，改用配方 `prebuilt` 指向的预制目录。预制目录缺失时当场终止。

## bake

```
gloves bake <配方> [--resume] [-j <n>] [--stage <阶段>] [--dry-run]
                     [--answer <键=值>]... [--passwords <文件>]
                     [--hal source|prebuilt] [--no-cache] [--profile <名称>]
```

按配方执行加工段。`--resume` 复用输入未变的阶段结果；`--stage` 限制执行到 `prepare`、`mix`、`bake` 或 `pack`；`--dry-run` 打印执行计划、占位值、宿主依赖与空间估算后退出。`@artifacts:<配方>@` 引用的依赖配方在进入 `mix` 前自动执行，并沿用父配方的 `--profile`、`--answer` 与 `--hal`。

`--answer` 预置交互项与每机占位值；`--passwords` 提供 `账号:crypt哈希` 文件；`--no-cache` 停用本轮编译缓存；`--profile` 选择配方构建档，缺省取值 `dev`。使用 `-v` 时开烤结束打印阶段度量表。

## list

```
gloves list
```

列出已产出 loaf 的 `loaf_id`、配方、片数、尺寸与构建时间。

## verify

```
gloves verify <loaf>
```

重算 payload 哈希并与 crumb 对照；声明 `stamp` 段的 loaf 连同印章一起核对。

## prune

```
gloves prune [-k/--keep <n>] [-n/--dry-run] [--cache]
```

每组配方保留最新 `n` 份 loaf（缺省 2），清理其余 loaf 与归档。`--cache` 同时清空编译缓存与摘要缓存。

## serve

```
gloves serve <loaf> [--channel <名称>] [--serial <序列号>] [--dry-run]
             [--override <键>=<值>]... [--init-esp] [--replace]
```

按配方 `serve` 段下发 payload。先重算哈希，再核对通道依赖与设备状态。`--channel` 选择 `fastboot` 或 `edl`；`--dry-run` 只打印计划；一次只执行一个通道。`--serial` 指定 fastboot 目标设备，环境变量 `ANDROID_SERIAL` 同效。

`--override` 按 YAML 覆盖 `serve` 段的指定键，支持列表序号与流式值，可重复给出；`--dry-run` 显示覆盖后的计划。`--init-esp` 与 `--replace` 只作用于 ESP 的 `sync` 步骤：前者抹掉分区并重建 FAT32，后者以来源文件覆盖设备上的 `keep`、`merge` 条目。

`sync` 执行 ESP 差异写入：读回设备上的 FAT32，把本配方条目与共享表显式登记的条目写入副本，再回写变更段，其他系统的文件保持原样。分区无法按 FAT32 识别或卷标与表声明相异时终止。`super:<逻辑分区>` 与 `super:metadata` 仅覆盖对应 extent 或元数据区；布局与设备相异时终止并提示整片写入 `super`。

## taste

```
gloves taste <loaf> [--check <名称>]... [--serial <序列号>] [--dry-run]
```

按配方 `taste` 段执行设备检查项。`--check` 只执行指定项；单项失败后继续执行后续检查，存在失败时返回 1。`--serial` 指定 adb 目标设备，`ANDROID_SERIAL` 同效。

## console

```
gloves console [--shell | --exec <命令> | --read <秒>] [--port <端口>]
               [--wait <秒>] [--expect <正则>] [--timeout <秒>] [--list] [--json]
```

将设备串口作为调试通道。`--shell`、`--exec`、`--read` 三者互斥。串口须在设备到达 BDS 启动项之前打开，`--wait` 先启动命令，再上电或复位。

- `--shell`：将本机终端接到设备 EFI Shell；标准输入须连接到终端；按 Ctrl-] 断开。
- `--exec`：执行一条命令并取回输出与退出码；`--expect` 按正则提前结束等待，`--timeout` 设置每个等待阶段的上限。
- `--read`：采集指定秒数的输出。
- `--list`：列出候选串口；`--port` 缺省时要求候选唯一。
- `--json`：输出端口、命令、输出与判定结果；仅用于 `--exec`、`--read`、`--list`。

## 退出码

| 码 | 含义 |
|:--|:--|
| 0 | 成功 |
| 1 | 预期错误（配方、材料、校验、下发失败） |
| 2 | 命令用法有误 |
| 3 | 功能尚未接入，或所需组件与设备资源缺失 |
| 130 | 用户中断 |
