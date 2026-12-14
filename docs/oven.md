# 加工段

`oven` 把 recipe、ingredient 与 pantry 变成 loaf。阶段固定为四个，串行执行：

| 阶段 | 动作 | 中间产物 |
|:--|:--|:--|
| `prepare` | 校验原料、展开源码、叠加补丁、生成配置 | `out/oven/<配方>/prepare/src/`、`patches.applied`、`crumb.json` |
| `mix` | 编译内核、U-Boot、树外模块、自编 HAL 与覆盖包，组装根文件系统 | `mix/build/`、`mix/artifacts/`、`mix/rootfs/`、`mix/log/` |
| `bake` | 按 slice 打包各片 payload | `bake/payloads/<slice>/`、`bake/its/`、`bake/ramdisk*` |
| `pack` | 组装 loaf、写成品 crumb、算 `loaf_id`、归档 | `out/loaf/<设备>-<系统>-<id8>/` 与同名 `.tar.zst` |

## crumb 与复用

每个阶段目录内有一份 `crumb.json`，记录输入摘要与工具版本，失败时带错误。`--resume` 按它
判定能否复用：输入与工具皆未变动时跳过该阶段，其余情况整阶段重做。

`prepare` 的输出按原料分开记指纹（`output.units`），mix 只把某单元自己那一条放进它的输入
指纹：改一个 HAL 的源码时只有这个单元重编。单元的完成记录另在 `mix/units.json`，中途终止
后 `--resume` 接着用剩下的产物；每个单元另记自己的 `elapsed_s` 与这一次的编译缓存命中数。

目录的内容指纹逐个文件算 `xxh3-128`，结果的 `(路径, 字节数, mtime_ns)` 与摘要一起记进
`cache/digest.sqlite3`：同一棵树第二次开烤省掉一遍读取。reflink 复制保留 mtime，
`prepare` 每轮重建的源码副本因此照常命中。`gloves prune --cache` 把这个缓存连同 ccache
一起清掉，清掉之后只是下一轮多读一遍字节，判定结果照旧。

阶段的 `crumb.json` 带一份 `metrics`：CPU 时间、进程树读写字节、内存峰值、排队等待与产物
实占增量。这些数字只作观察，不参与复用判定；`-v` 下终端另打印一张汇总表，列出 CPU 时间
最多的三个进程与各阶段的明细位置。

明细写在阶段目录的 `profile/` 下，供分析性能瓶颈：

| 文件 | 内容 |
|:--|:--|
| `samples.ndjson` | 每行一次采样：进程数、常驻内存合计、CPU 与四个 IO 计数器的增量、各类等待的增量 |
| `commands.ndjson` | 每行一条外部命令：标签、命令行、工作目录、起始偏移、用时、CPU 时间、子树峰值内存与退出码 |
| `processes.json` | 按进程名归并的用量：出现次数、CPU 时间、读写字节与峰值内存，按 CPU 时间降序 |

三条口径：CPU 时间与读写字节按 0.5 秒一次采样本进程的进程树，存活期短于采样间隔的进程
漏记，经 iSCSI 或 NFS 挂载的原料树只体现在逻辑字节里；单条外部命令的用时、CPU 时间与峰值
内存取自 `os.wait4` 的 rusage，不受采样间隔影响，峰值是子树里最大的那个进程；等待读本进程
所在 cgroup 的 `*.pressure`，`some` 是至少一个任务在等的累计时间，`full` 是全部任务都在等的
累计时间，IO 的 `some` 与内存的 `full` 最能说明瓶颈落在哪里。复用阶段的 crumb 与明细都留着
上一轮那份，不重写。

阶段内的外部命令统一经 `gloves/command.py` 执行，每个阶段收尾时一次性写出上述三份明细；
只做逐文件探测的几条直调（例如 ext4 的 `debugfs` 查询）不进命令清单。

`prepare` 先按 `pantry/<设备>/.state/` 的步骤指纹核对 pantry 条目：记录缺失或引用内容已变时
终止，并提示先执行 `gloves fetch`。`op: command` 的产物由脚本现生成，只改脚本读的文件时
产物内容照旧，阶段输入指纹看不出差别，这一道核对把旧产物挡在开烤之前。

构建时间固定为 `SOURCE_DATE_EPOCH`（缺省 0），文件的 UUID 与 hash_seed 按切片名派生。同一份
输入重做一遍，payload 的哈希与 `loaf_id` 都相同。

## 编译

`mix` 按配方声明的 `build` 段执行：环境变量、铺入源码树的文件、`defconfig` 与 Kconfig 片段、
构建目标、产物收集。内核命令行与 U-Boot 共用同一套流程；`modules` 把板级清单的依赖闭包
平铺成 Android 的模块布局，`kmi` 在编译后核对 GKI 导出符号。

自编的 bionic HAL 经 `build.soong`，在 AOSP 树里按 soong 生成的 ninja 编；框架配置覆盖包经
`build.apk`，由 aapt2、zipalign 与 apksigner 产出。两者皆接受 `--hal prebuilt`，此时不编译，
改从配方声明的 `prebuilt` 目录导入。

`--hal prebuilt` 采用的目录与 `mix/artifacts/<角色>` 同形，因此第一次在 AOSP 树里把自编单元编通
之后，把 `out/oven/<设备>/<系统>/mix/artifacts/<角色>` 整棵复制到配方 `prebuilt` 指向的位置
（`pantry:hal/audio-hal` 即 `../StrayLoaf/pantry/<设备>/hal/audio-hal`），此后 `--hal prebuilt`
由 pantry 组装 vendor，AOSP 树与 soong 的编译环节可以整段省掉。复制按整棵目录进行：只补其中
几个文件时，vendor 段的清单与根会同 pantry 目录里的实际内容错开。刷新之后跑一次
`gloves bake <配方> --hal prebuilt --dry-run`，`mix` 里这些单元应当整段跳过。

`build.script` 的单元把整套构建交给配方给的脚本：`mix` 在铺好的源码树里以
`bash <脚本> <参数...>` 执行，工作目录为源码树根，环境由 `crumb.kernel_env()`、工具链与
`build.env` 合并之后叠在调用方的环境之上（`cargo` 与 `rustup` 靠 `HOME`、`CARGO_HOME`、
`ANDROID_NDK_HOME` 找自己的东西），日志写 `log/<单元>.log`。脚本以非零退出时终止并附日志尾部，
`outputs` 与 `build.cache` 的用法与其他单元相同。脚本路径先按配方目录、再按仓库根解析，
`tools/host/qcom/edk2-build.sh` 这类仓库内共用的脚本因此不必复制进配方目录；
`recipe/dby-w09/skyward/build.sh` 放在配方目录里，只服务那一份配方。脚本内容与
`build.files` 的来源内容一起计入单元与阶段指纹，改一行脚本即重做 mix。

声明 `build.cache: true` 的 make 类单元走 `cache/` 下的共享 ccache：`cache/ccache-bin/` 是伪装
目录，编译器名指向 ccache，内核 Makefile 里写死的 `CC` 与 `HOSTCC` 不用改。缓存上限与压缩在
`cache/ccache/ccache.conf`，首次使用时铺默认值；命中与未命中数记进 mix crumb 的 `cache`
字段。`--no-cache` 临时关掉，`gloves prune --cache` 清空缓存。

树外包经 `build.dkms`：`mix` 按包的 `sources` 清单从内核原料的 prepare 产物里取出驱动源码，
叠上用配方声明的板级补丁，再对那个内核单元的构建树交叉编译。构建树由该单元的
`modules_prepare` 目标准备出来，`.config` 与 `Module.symvers` 取自发行版头文件包，因此
编出的 `.ko` 与设备上运行的内核同一个版本串、同一份导出符号。

每个树外包出两份产物：`artifacts/<角色>/modules/` 里的 `.ko` 与 `artifacts/<角色>/source/` 里
的包源码。rootfs 装完包之后，前者铺进 `/usr/lib/modules/<版本>/updates/dkms/`，后者铺进
`/usr/src/<包名>-<版本>/`，两边都完事之后跑一次 `depmod`。两份的版本串一致才动手：
rootfs 里的发行版内核与模块头对不上时就在这一步终止，提示同步内核原料与头文件包。

编译环境从内核单元的 `build.env` 继承，`ARCH` 与 `CROSS_COMPILE` 因此只在内核一处声明：
这两项缺席时 kbuild 会改用宿主编译器与宿主头文件目录，直到编译阶段才以缺 `asm/compiler.h`
一类错误暴露。

## 交付包

```
out/loaf/dby-w09-archlinux-3f9a1c02/
├── crumb.json              顶层溯源记录
├── .build-number           构建序号
├── fit/
│   ├── payload.itb
│   └── crumb.json          单片溯源记录
└── rootfs/
    ├── payload.img
    └── crumb.json
out/loaf/dby-w09-archlinux-3f9a1c02.tar.zst
```

payload 保留格式的原生扩展名。crumb 记录配方全名、设备与系统、各片哈希与尺寸、原料版本与
来源，声明了 `stamp` 段时还带印章与签名；`loaf_id` 由各片哈希按字节序拼接，再算 SHA-256 的
前 8 位。

`gloves verify` 重算 payload 哈希并与 crumb 对照，`gloves serve` 在下发前做一次同样的核对，
`gloves prune` 按 `.build-number` 清理旧的 loaf 与归档，阶段目录保持原样。
