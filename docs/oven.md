# 加工段

更新时间：2026-12-23 19:02 +08:00

`oven` 把 recipe、ingredient 与 pantry 变成 loaf。阶段固定为四个，串行执行：

| 阶段 | 动作 | 中间产物 |
|:--|:--|:--|
| `prepare` | 校验原料、展开源码、叠加补丁 | `out/oven/<配方>/prepare/src/`、`patches.applied`、`crumb.json` |
| `mix` | 配置并编译内核、U-Boot、树外模块、自编 HAL 与覆盖包，组装根文件系统 | `mix/build/`、`mix/artifacts/`、`mix/rootfs/`、`mix/pacman/`、`mix/vendor/`、`mix/log/`、`mix/units.json`、`mix/answers.json`、`crumb.json` |
| `bake` | 按 slice 打包各片 payload，按需合成 ramdisk | `bake/payloads/<slice>/`、`bake/its/`、`bake/edk2/`、`bake/dtb/`、`bake/bootconfig/`、`bake/boot/`、`bake/ramdisk/`、`bake/ramdisk.cpio*`、`crumb.json` |
| `pack` | 组装 loaf、写成品 crumb、算 `loaf_id`、归档 | `out/loaf/<设备>-<系统>-<id8>/` 与同名 `.tar.zst` |

`mix/pacman/`、`mix/vendor/`、`mix/answers.json` 只在配方声明对应段时出现；`bake` 的
`its/`、`edk2/`、`dtb/`、`bootconfig/`、`boot/` 随切片格式按需生成，`ramdisk/` 与
`ramdisk.cpio*` 在配方声明 `ramdisk` 段时生成。配方用顶层 `stages` 声明阶段范围，缺省为
四阶段；基座配方写 `[prepare, mix]`，请求 `bake` 与 `pack` 时给出警告并跳过这两段，`mix`
结束后正常退出。

## crumb 与复用

每个阶段目录内有一份 `crumb.json`，记录输入清单与摘要、工具版本、`source` 源码指纹，失败
时带错误。`--resume` 按它判定能否复用：状态为 `ok` 且 `inputs_digest` 与本次一致时跳过该
阶段，其余情况重做该阶段。复用只看 crumb 的记录，上一轮产物按原样沿用。

`depends` 中被 `@artifacts:<配方>@` 引用的配方先于父配方执行：依赖按声明顺序深度优先展开，
阶段范围按依赖配方的 `stages` 声明，基座配方写 `[prepare, mix]` 止于 `mix`。依赖阶段始终按自身
crumb 与单元指纹判定复用，父配方带不带 `--resume` 都沿用已完成的结果；profile、`--answer`
与 `--hal` 沿用父配方，产物、度量与明细写进依赖自己的阶段目录。`depends` 中仅供 esp 表读取
的配方不进入这条链路。

`prepare` 的输出按原料分开记指纹（`output.units`），`mix` 的阶段输入把每一条单元指纹都收
进来，另在 `mix/units.json` 逐个单元记 `digest`、`artifacts`、`kmi`、`elapsed_s` 与本轮编译
缓存命中数。两层判定的效果：改一个 HAL 的源码时阶段输入摘要随之变化，该单元重编，其余
单元凭各自的单元指纹沿用 `artifacts/` 里的产物与增量构建树；改加工段实现时阶段摘要让
`mix` 重做，已完成单元的单元指纹排除手套源码，产物仍在磁盘上时照旧复用。中途终止后
`--resume` 接着使用已完成的单元。

配方文本材料进入指纹前按消费方式归一化：YAML 配方卡、Kconfig 片段、设备树与 FIT 模板、
C 头文件、逐行清单、命令行与 bootconfig 去掉注释、空行与格式差异，Kconfig 的
`# CONFIG_X is not set` 行保留为配置值。脚本、补丁以及逐字节复制进镜像的文件保持原始
字节摘要，注释与空白同样属于产物内容。

目录的内容指纹逐个文件算 `xxh3-128`，结果的 `(路径, 字节数, mtime_ns)` 与摘要一起记进
`cache/digest.sqlite3`：同一棵树第二次开烤省掉一遍读取。reflink 复制保留 mtime，
`prepare` 每轮重建的源码副本因此照常命中。`gloves prune --cache` 把这个缓存连同 ccache
一起清掉，清理之后下一轮仅多读一遍字节，判定结果照旧。

阶段的 `crumb.json` 带一份 `metrics`：CPU 时间、进程树读写字节、内存峰值、排队等待与产物
实占增量。这些数字只作观察，复用判定忽略它们；`-v` 下终端另打印一张汇总表，列出 CPU 时间
最多的三个进程与各阶段的明细位置。

明细写在阶段目录的 `profile/` 下，供分析性能瓶颈：

| 文件 | 内容 |
|:--|:--|
| `samples.ndjson` | 每行一次采样：进程数、常驻内存合计、CPU 与四个 IO 计数器的增量、各类等待的增量 |
| `commands.ndjson` | 每行一条外部命令：标签、命令行、工作目录、起始偏移、用时、CPU 时间、子树峰值内存与退出码 |
| `processes.json` | 按进程名归并的用量：出现次数、CPU 时间、读写字节与峰值内存，按 CPU 时间降序 |

统计依据如下。阶段总 CPU 时间取自 `getrusage`，覆盖本进程与全部已回收子进程，为精确值；
按进程的 CPU 时间与读写字节按 0.5 秒一次采样进程树，`/proc/<pid>/io` 的计数器随进程退出
消失，存活期短于采样间隔的进程漏记，经 iSCSI 或 NFS 挂载的原料树只体现在逻辑字节里；
单条外部命令的用时、CPU 时间与峰值内存取自 `os.wait4` 的 rusage，不受采样间隔影响，峰值
为子树中占用最大的进程；等待读本进程所在 cgroup 的 `*.pressure`，`some` 为至少一个任务
等待的累计时间，`full` 为全部任务等待的累计时间，IO 的 `some` 与内存的 `full` 用于定位
瓶颈位置。复用阶段保留上一轮的 crumb 与明细。

阶段内的外部命令统一经 `gloves/command.py` 执行，每个阶段收尾时一次性写出上述三份明细；
只做逐文件探测的几条直调（例如 ext4 的 `debugfs` 查询）直接调用 `subprocess`，命令清单里
没有它们。

`prepare` 先按 `pantry/<设备>/.state/<系统>/` 的步骤指纹核对 pantry 条目：记录缺失或引用内容已变
时终止，并提示先执行 `gloves fetch`。`op: command` 的产物由脚本现生成，只改脚本读取的
文件时产物内容照旧，阶段输入指纹无法反映这类改动，这道核对在开烤之前拦下旧产物。

构建时间固定为 `SOURCE_DATE_EPOCH`（缺省 0）；文件的 UUID 与 hash_seed 按
`<配方全名>/<切片名>` 派生，AVB 的 salt 按 `<配方全名>/<切片名>/avb` 派生。同一份输入重做
一遍，payload 的哈希与 `loaf_id` 都相同。

内核的 `UTS_VERSION` 另读取 `KBUILD_BUILD_TIMESTAMP`、`KBUILD_BUILD_VERSION`、
`KBUILD_BUILD_USER` 与 `KBUILD_BUILD_HOST`，这四项缺省采用当前时刻、每次自增的
`.version` 序号、whoami 与 hostname。`crumb.kernel_env()` 把它们固定成 `SOURCE_DATE_EPOCH`
的 UTC 文本、1 与 `strayloaf@<设备名>`，同一份源码两次编译的内核 Image 因此逐字节相同。
构建时刻进入 `bake` 与 `pack` 的输入指纹；改了 `SOURCE_DATE_EPOCH` 之后重编内核使用
`--stage mix`。

## 编译

`mix` 按配方声明的 `build` 段执行：环境变量、铺入源码树的文件、`defconfig` 与 Kconfig 片段、
构建目标、产物收集。内核命令行与 U-Boot 共用同一套流程；`modules` 把板级清单的依赖闭包
平铺成 Android 的模块布局，`kmi` 在编译后核对 GKI 导出符号。预编译内核的 `kmi.exports`
列出镜像外官方模块导出的符号名，`kmi` 核对时与 `Module.symvers` 的导出取并集。

自编的 bionic HAL 经 `build.soong`，在 AOSP 树里按 soong 生成的 ninja 编；框架配置覆盖包经
`build.apk`，由 aapt2、zipalign 与 apksigner 产出。两者皆接受 `--hal prebuilt`，此时跳过
编译，改从配方声明的 `prebuilt` 目录导入。

`--hal prebuilt` 采用的目录与 `mix/artifacts/<角色>` 同形，因此第一次在 AOSP 树里把自编单元
编译成功之后，把 `out/oven/<设备>/<系统>/mix/artifacts/<角色>` 整棵复制到配方 `prebuilt`
指向的位置（`pantry:hal/prebuilt/audio@36` 即 `../StrayLoaf/pantry/<设备>/hal/prebuilt/audio@36`），此后
`--hal prebuilt` 由 pantry 组装 vendor，AOSP 树与 soong 的编译环节整段省略。复制按整棵目录
进行：只补其中几个文件时，vendor 段的清单与根会同 pantry 目录里的实际内容错开。刷新之后
执行一次 `gloves bake <配方> --hal prebuilt --dry-run`：这一步执行开烤前的静态校验，逐个
核对预制目录，缺失时当场报出。正式开烤后，成品 crumb 的 `inputs.hal` 记为 `prebuilt`，
对应的 ingredient 条目带 `pick: prebuilt` 与预制目录的内容指纹。

`build.script` 的单元把整套构建交给配方给出的脚本：`mix` 在铺好的源码树里以
`bash <脚本> <参数...>` 执行，工作目录为源码树根，环境由 `crumb.kernel_env()`、工具链与
`build.env` 合并之后叠在调用方的环境之上（`cargo` 与 `rustup` 靠 `HOME`、`CARGO_HOME`、
`ANDROID_NDK_HOME` 定位各自的组件），日志写 `log/<单元>.log`。脚本以非零退出时终止并附日志
尾部，`outputs` 与 `build.cache` 的用法与其他单元相同。脚本路径先按配方目录、再按仓库根
解析，`tools/host/qcom/edk2-build.sh` 这类共用脚本按仓库根路径引用；
`recipe/dby-w09/skyward/build.sh` 放在配方目录里，只服务那一份配方；预编译 GKI 内核的
混合构建脚本 `tools/host/qcom/gki-mixed-build.sh` 在官方产物目录上生成模块构建树、板级模块与
设备树，把官方 system_dlkm 的导出符号与 CRC 并入混合构建的符号输入，并收集官方模块替换
同名本地产物。脚本内容、补丁与 `build.files` 的来源内容一起计入单元与阶段指纹：脚本与补丁按原始字节，
文本材料按类型去掉注释与空行，`build.requires` 列出的其它原料 prepare 指纹同样计入，
改一行脚本或有效内容即重做 mix。

声明 `build.cache: true` 的 make 类单元使用 `cache/` 下的共享 ccache：`cache/ccache-bin/` 为
伪装目录，编译器名指向 ccache，内核 Makefile 里固定指定的 `CC` 与 `HOSTCC` 保持原样。缓存
上限与压缩在 `cache/ccache/ccache.conf`，首次使用时写入默认值；命中与未命中数记进 mix
crumb 的 `cache` 字段。`--no-cache` 临时关闭，`gloves prune --cache` 清空缓存。

树外包经 `build.dkms`：`mix` 按包的 `sources` 清单从内核原料的 prepare 产物里读取驱动源码，
叠上用配方声明的板级补丁，再对那个内核单元的构建树交叉编译。构建树由该单元的
`modules_prepare` 目标准备，`.config` 与 `Module.symvers` 取自发行版头文件包，因此编出的
`.ko` 与设备上运行的内核同一个版本串、同一份导出符号。

每个树外包产出两份产物：`artifacts/<角色>/modules/` 里的 `.ko` 与 `artifacts/<角色>/source/`
里的包源码。rootfs 装完包之后，前者铺进 `/usr/lib/modules/<版本>/updates/dkms/`，后者铺进
`/usr/src/<包名>-<版本>/`，两边都完成之后执行一次 `depmod`。两份的版本串一致才写入：
rootfs 里的发行版内核与模块头不匹配时在这一步终止，提示同步内核原料与头文件包。

树外内核模块经 `build.kbuild`：`mix` 对配方里的内核构建树执行
`make -C <内核构建树> M=<模块树> modules`，复用该树准备的构建环境与 `Module.symvers`；
`build.kbuild.extra` 列出的单元先编完，额外符号表经 `KBUILD_EXTRA_SYMBOLS` 传入。每个单元的
`.ko` 落到 `artifacts/<角色>/modules/`，全部单元再由 `mix` 汇总到
`artifacts/dlkm/modules/lib/modules/<版本>/`，运行 `depmod` 并写出按依赖排序的 `modules.load`。
Android 配方把该目录作为 `vendor_dlkm` ext4 切片的来源，分区标签由配方给出的
`file_contexts` 写进 ext4，设备侧由 `dlkm` 模块的 init 服务按清单加载。单元声明 `signing_key`
或内核单元声明该密钥时，kbuild 在编译后用内核构建树的 `scripts/sign-file` 与证书签名每份
`.ko`，核对签名标记、`modinfo` 的签名者与 vermagic；内核单元的 `build.modules` 从脚本产出的
签名安装树收集模块与索引。profile 环境与片段经 mix 注入脚本和 kbuild 单元，并写入 mix crumb
的 `build` 字段。

kbuild 单元的产物按内核版本与单元输入指纹写入
`pantry/<设备>/kernel-module/<内核版本>/<指纹>/<角色>/`；下次同版本与同输入指纹的单元直接从
该预制目录铺进 `mix/artifacts/<角色>/modules/`，不再执行编译。缓存元数据 `meta.json` 记录
模块清单与目录内容指纹，命中前逐项核对目录内容；内核版本、模块源码、内核配置或签名密钥
变化时生成新的缓存目录。

编译环境从内核单元的 `build.env` 继承，`ARCH` 与 `CROSS_COMPILE` 因此只在内核一处声明：
这两项缺失时 kbuild 会改用宿主编译器与宿主头文件目录，直到编译阶段才以缺少
`asm/compiler.h` 一类错误暴露。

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
来源；声明了 `stamp` 段时带印章与签名，未声明时 `stamp.algorithm` 记为 `none`，读者据此
看出这份 loaf 未签名。

`loaf_id` 由各片按「`<切片名>:<sha256>` 一行、按切片名的 UTF-8 字节序排序、以换行连接」
拼成文本，计算 SHA-256 的前 8 位；切片名参与计算。

`gloves verify` 重算 payload 哈希并与 crumb 对照，`gloves serve` 在下发前做一次同样的核对，
`gloves prune` 按 `.build-number` 清理旧的 loaf 与归档，阶段目录保持原样。
