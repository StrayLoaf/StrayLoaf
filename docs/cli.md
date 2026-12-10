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

已有的 pantry 条目在跳过之前核对两件事：配方声明的 `hash` 或 `tree`，以及上一轮记在
`pantry/<设备>/.state/<id>.json` 的步骤指纹。指纹覆盖条目定义与它引用的内容，因此改掉
`op: command` 的 `run` 与 `args` 里指向的仓库文件后，下一轮 `fetch` 自动重建该条目，无需
`--force`。

`source: local` 的原料不复制到 `ingredient/`：`prepare` 直接从配方里的目录读取，源码树本身
就是输入指纹。改了这份源码，`prepare` 与 `mix` 的复用判定随之失效并重做，不需要 `--force`。

声明 `submodules: true` 的 `git` 来源在检出之后递归补齐子模组
（`git submodule update --init --recursive --depth 1`），沿用外层仓库的低速中止判定与进度显示。
判定先在本地做：`git submodule status` 里以 `-` 开头的行是尚未检出的项，全部就位时这一轮
不访问远端。中断过的树重跑一次 `fetch` 即可补齐，已就位的部分照旧复用。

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

带上全局开关 `-v/--verbose`（位置在子命令之前，例如 `gloves -v bake dby-w09/aosp16`）时，
开烤结束多打一张阶段度量表：每个阶段的用时、CPU 占用核数、内存峰值、进程树读写字节、IO 与
内存的排队等待与阶段目录的实占增量，每个阶段下面一行列出 CPU 时间最多的三个进程名，末尾
给出各阶段的明细目录；各阶段均复用时不列数字。mix 另外按用时降序列出本轮最慢的五个单元与
各自的编译缓存命中数。

阶段度量总是采集并写进 `out/oven/<设备>/<系统>/<阶段>/crumb.json` 的 `metrics` 字段，命令
级结算与时间曲线写进同目录的 `profile/`（`commands.ndjson`、`samples.ndjson`、
`processes.json`），单元用时写进 `mix/units.json` 的 `elapsed_s`，与 `-v` 开关无关。读这些
数字时记得四条口径：CPU 时间取自 `getrusage`，覆盖全部子进程，是精确的一项；读写字节与按
进程的 CPU 时间按 0.5 秒一次采样进程树，`/proc/<pid>/io` 的计数器随进程退出消失，存活期短于
采样间隔的进程漏记；单条外部命令的用时、CPU 时间与峰值内存取自 `os.wait4` 的 rusage，不受
采样间隔影响；`rchar` 与 `wchar` 是逻辑字节，`read_bytes` 与 `write_bytes` 是块层字节，经
iSCSI 或 NFS 挂载的原料树只在逻辑字节里出现。

分析瓶颈时先看进程名与等待排在哪儿，再按时序看去在哪一段：

```bash
jq -r '.processes[] | [.name, .instances, .cpu_s, .wchar] | @tsv' \
  out/oven/dby-w09/aosp16/mix/profile/processes.json | head -5
jq -r 'select(.wait_io > 0) | [.t, .procs, .rss, .wait_io] | @tsv' \
  out/oven/dby-w09/aosp16/mix/profile/samples.ndjson | head -5
jq -sr 'sort_by(-.elapsed_s) | .[:5][] | [.elapsed_s, .rss_peak_bytes, .label] | @tsv' \
  out/oven/dby-w09/aosp16/mix/profile/commands.ndjson
```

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

## console

```
gloves console [--shell | --exec <命令> | --read <秒>] [--port <路径>]
               [--expect <正则>] [--timeout <秒>] [--list] [--json]
```

把设备的串口当作调试通道。设备侧固件把 UEFI Shell 挂在 USB CDC-ACM 终端上，屏幕不
参与这条通道，开机之后主机随时连上就是 Shell 提示符。

不带操作（或给出 `--shell`）时把本机终端接到设备侧的 Shell，等同 `adb shell`：行编辑、
历史与 Ctrl-C 都由设备侧的 EFI Shell 处理，本机终端只搬运字节。按 Ctrl-] 断开并恢复本机
终端的属性。设备侧终端按 80 列建模，本机终端也设成 80 列宽时显示才对齐。

`--exec <命令>` 执行一条命令，输出写到标准输出，退出码取设备侧的 `lasterror`：
`0x0` 返回 0，其余状态一律返回 1。命令回显、ANSI 光标序列与提示符都由这一层剥掉。
发送之前先等一次 Shell 提示符，设备还没起 Shell 时按失败返回。命令自己读标准输入时
（例如进入另一个交互程序），随后那行结束标记会被它吃掉，这类场景改用 `--shell`。

`--expect <正则>` 改变停止条件：输出匹配该正则就立即返回，不取退出码；未命中时退出码
为 1，已经收到的字节照常写出。`--timeout` 是等待提示符、命令与结束标记的上限，缺省
10 秒。

`--read <秒>` 只采集指定时长的输出，不发送任何内容，用于判断设备当下停在哪一步。

`--list` 列出候选端口：`/dev/ttyACM*` 与 `/dev/ttyUSB*`，`/dev/serial/by-id` 的稳定别名
一并打印。`--port` 缺省时要求候选唯一，多于一个时终止并打印全部候选，避免选到旁路设备。

`--json` 把端口、别名、命令、输出与判定结果一次交出：

```json
{"port": "/dev/ttyACM0", "alias": "...", "command": "dh -p UsbAcmSerialDxe",
 "output": "...", "matched": true, "timed_out": false, "status": "0x0"}
```

串口以 raw 模式打开，字节不做改写；会话模式只在本机终端上把 LF 补成 CRLF，行编辑与
历史留给设备侧的 Shell；`--exec` 另外剥掉回显、ANSI 与提示符。

设备侧入口在 `recipe/dby-w09/edk2/`：`SerialShell` 应用由 SimpleInit 的启动项按
`efi_fv_guid` 装载，把固件卷里的 EFI Shell 接到 USB ACM 终端上。启动项见
`files/simpleinit.static.uefi.cfg`：`boot.timeout = 0` 与 `boot.default = "serial-shell"`
让设备上电直接进 Shell，`timeout` 改回 -1 则停在启动菜单。在 Shell 里执行 `exit` 回到
启动菜单，串口这条通道随之关闭；要回到 Android 就在菜单里选对应启动项。

## 退出码

| 码 | 含义 |
|:--|:--|
| 0 | 成功 |
| 1 | 预期错误（配方、材料、校验、下发失败） |
| 2 | 命令用法有误 |
| 3 | 功能尚未接入 |
| 130 | 用户中断 |
