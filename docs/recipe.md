# 配方

更新时间：2026-12-24 18:48 +08:00

一份配方对应「一台设备上的一个系统」，文件位于 `recipe/<设备>/<系统>/recipe.yaml`，全名写作
`<设备>/<系统>`。同一设备可以并存多份系统配方，设备代号单独保留，pantry 等设备级材料据此
定位。字段与行为以本文为准；阶段执行、进度与产物布局见 [oven.md](oven.md)。

顶层字段：

| 字段 | 含义 |
|:--|:--|
| `schema` | 格式版本，当前为 `1` |
| `device` | 设备代号，须为单一路径分量 |
| `system` | 系统名，须为单一路径分量 |
| `description` | 一句话说明 |
| `stages` | 阶段范围，取四阶段的非空前缀，缺省全部四阶段；基座配方写 `[prepare, mix]` 以跳过 `bake` 与 `pack` |
| `modules` | 从依赖配方导入模块的列表或映射；项可写 `<设备>/<系统>[/<模块根>]`，或写 `{<设备>/<系统>[/<模块根>]: [模块@代际...]}` 只导入列出的模块，配方全名须同时写进 `depends`；内核模块基座经模块根选择 `ACK/` 或 `Linux/` |
| `depends` | 依赖配方列表；`@artifacts:<配方>@` 引用的配方先自动烘烤，esp 表按它查找共享表 |
| `profiles` | 构建 profile 映射，每项含 `env` 与 `fragments`；缺省 `dev`，由 `gloves bake --profile` 选择 |

必填段为 `hardware`、`inputs`、`slices`；`rootfs`、`stamp`、`serve`、`taste`、`vendor`、
`ramdisk`、`esp`、`depends` 按需出现，其中 `depends` 见 [esp 与 depends](#esp-与-depends)。
`stages` 缺省为 `[prepare, mix, bake, pack]`；声明 `slices` 时须包含 `bake` 与 `pack`，
省略 `bake` 与 `pack` 时不得声明 `slices`。配方声明止于 `mix` 时，`gloves bake` 给出警告、
执行完 `mix` 后正常退出。
配方目录直接存放自身材料：`patches/`、`dts/`、`fragments/`、`include/`、`lists/`、
`boot/` 与 `selinux/` 等按用途命名；单元源码与伴随材料收在模块根下，内核基座配方用
`modules/<id>/`，共享内核模块基座在同设备 `StaryLoaf-KernelModule/ACK/<id>/` 与
`StaryLoaf-KernelModule/Linux/<id>/`，通用硬件接口基座在同设备 `StaryLoaf-HAL/hal/<id>/`，
系统配方在配方根下保留 `service/<id>/`（面向用户）。配方显式写出引用路径，跨配方引用写
`../<系统>/<目录>/...`。

## 模块目录

配方模块根下的 `<id>/module.yaml` 把单元的源码、构建声明与 `vendor` 伴随材料收在
一处。模块根按配方用途决定：`modules/` 存放自编树外内核模块，`ACK/` 与 `Linux/` 存放
共享内核模块基座按内核系列分开的单元，`hal/` 存放通用硬件接口基座，`service/` 存放
系统侧应用与覆盖包。内核模块根与 `hal/`、`service/` 之间不得混用，`modules/` 也只能单独
出现；混用时在静态校验阶段终止。内核模块基座的 `module.yaml` 并入消费配方的
`inputs.ingredient` 后，由消费配方针对自身内核构建树编译；其余模块从依赖配方导入时只提供
伴随文件与外部产物根。`module.yaml` 同时成为 `inputs.ingredient` 中名为 `<id>` 的角色，
`vendor` 段的清单、文件、符号链接与 SELinux 片段并入配方的 `vendor` 段。配方正文无需
重复声明该单元的构建块与 vendor 条目。

模块目录固定为 `module.yaml`、`src/`、可选的 `files/`、`selinux/` 与 `vendor.list`。
`files/` 下的文件按模块便于维护的名字存放，进入镜像后的设备路径由 `module.yaml` 中
`vendor.files` 每项的 `to` 字段给出；`vendor.lists` 只声明来自构建产物根的路径。

`module.yaml` 字段：

| 字段 | 含义 |
|:--|:--|
| `schema` | 格式版本，当前为 `1` |
| `name` | 模块标识，须与目录名一致，可直接用作原料角色与目录名 |
| `version` | 模块版本，须写成字符串，同时充当原料版本 |
| `kind` | 单元类别：`hal`、`app`、`overlay`、`kernel`、`files` |
| `description` | 一句话说明 |
| `depends` | 依赖的模块标识列表；合并顺序按依赖优先 |
| `load_order` | 同层加载顺序的整数，缺省 `0`，较小的排在前面 |
| `interfaces` | 接口约束列表，每项 `{kind, name, version}`；`kind` 取 `aidl`、`hidl`、`kmi` |
| `firmware` | 固件路径列表 |
| `source`、`path`、`prebuilt`、`build` | 与 `inputs.ingredient` 同名字段，`path` 相对模块目录 |
| `generations` | 代际列表，每项为系统 SDK 版本字符串；声明后导出 `<id>@<代际>` 模块 |
| `vendor` | 伴随材料，字段见下 |

模块声明 `generations` 后，同一份 `src/`、`files/`、`selinux/` 与 `vendor.list` 由各代际共享，模块名记为 `<id>@<代际>`。代际差异放在 `gen/<代际>/`：`module.yaml` 写覆盖字段，按映射递归合并，列表与标量整项替换；同名文件优先从变体目录解析，缺项回落到单元根。`prebuilt` 字符串里的 `{generation}` 替换为当前代际。系统配方在 `modules` 的映射项中显式列出启用的模块；省略 `@` 时按 `hardware.sdk` 匹配同名代际，单一候选直接选用，多候选且无匹配时终止。

`vendor` 可由四部分组成：

- `lists`：相对模块目录的清单路径，或 `{list, roots}`；清单沿用 `vendor.lists` 的「路径 标签 [来源根]」格式。
- `files`：与 `vendor.files` 同形的 `{from, to, label}`，`from` 相对模块目录，`to` 给出设备路径。
- `links`：与 `vendor.links` 同形的 `{to, target, label}`。
- `selinux`：`sepolicy` 与 `file_contexts` 两份相对路径；构建阶段用配方 `pantry` 的
  `vendor-policy.py --vendor-modules <模块根>` 合并各模块的 `selinux/vendor_sepolicy.cil`，
  该选项可重复，硬件接口基座与系统配方的 `service/` 分别传入，同名模块以后给出的目录为准；`file_contexts` 由模块自动追加到
  `etc/selinux/vendor_file_contexts`。

合并时为模块登记两处来源根：`<id>-root` 指向 `@artifacts/<id>`，从依赖配方导入的模块指向
`@artifacts:<配方>@/<id>`，`--hal prebuilt` 下改由模块的 `prebuilt` 定位预制目录；存在
`files/` 时 `<id>-files` 指向该目录。`vendor.lists` 的缺省来源根依次为这两个。`vendor.files`
的条目可写入 `append: true`，由第一个条目建立目标文件，后续片段依次合并到同一路径。
没有 `vendor` 段也没有 `slices` 的基座配方（如 `dby-w09/ACK-6.18-Loaf`、
`dby-w09/StaryLoaf-HAL` 与 `dby-w09/StaryLoaf-KernelModule`）只导出原料角色，不组装自己的
vendor 树。

## hardware

| 字段 | 含义 |
|:--|:--|
| `soc` | 平台代号 |
| `sdk` | 系统 SDK 版本，供代际模块裸名回落匹配 |
| `kernel_flavor` | `mainline`、`gki` 或 `vendor` |
| `libc` | `glibc` 或 `bionic` |
| `bootloader` | 引导链标识 |
| `dtb` | 设备树源文件，相对配方目录 |
| `partitions` | 烧写目标与约束：`bootloader`、`rootfs`、`forbidden` 列表、`super` 容量；其余键写分区容量（如 `recovery: 128M`），供 `avb` 段按分区名读取尺寸 |
| `features` | 硬件特性列表 |

## inputs

`inputs.ingredient` 声明要哪些原料，键名即角色；`inputs.material` 声明设备材料所在的位置；
`inputs.toolchain` 声明编译器；`inputs.placeholders` 与 `inputs.pantry` 分别声明每机占位值与
要抽取的二进制材料。

`inputs.toolchain` 字段：

| 字段 | 含义 |
|:--|:--|
| `cross` | 交叉编译器前缀，`build.env` 里的 `{cross}` 展开为它 |
| `llvm` | AOSP 预编译包名或版本，同时把 `clang` 计入宿主依赖 |
| `rust` | rustup 里的 toolchain 名，同时把 `rustc` 与 `cargo` 计入宿主依赖 |
| `ndk` | 为 Android 目标编译时置真，把 `cargo-ndk` 计入宿主依赖；NDK 位置由 `ANDROID_NDK_HOME` 给出 |

`inputs.material` 字段：

| 字段 | 含义 |
|:--|:--|
| `images` | 分区镜像目录，缺省 `pantry/<设备>/images` |
| `files` | 普通文件与厂商库目录，缺省 `pantry/<设备>/` |
| `edl` | EDL 备份目录，缺省 `pantry/<设备>/edl` |
| `ota` | OTA 包目录，缺省 `pantry/<设备>/ota` |
| `host` | 主机固件目录，缺省 `/usr/lib/firmware` |
| `upstream` | 上游文件的下载基地址（缺省采用 linux-firmware 的上游基地址），由 `upstream:` 条目拼出完整 URL，缓存位于 `pantry/<设备>/.cache/upstream/` |

材料缺失时，终端交互给出提示并询问位置；非终端运行用 `--material <键>=<位置>` 预置。

### 原料

每条原料的字段：

| 字段 | 含义 |
|:--|:--|
| `version` | 版本字符串，决定 `ingredient/<种类>/<版本>/` |
| `source` | `git`、`tarball`、`local` 或 `prebuilt` |
| `url`、`ref`、`sha256`、`hash` | 对应来源的定位与校验；`tarball` 用 `sha256` 或 `hash: <算法>:<值>` 固定字节 |
| `path` | `local` 来源的仓库内位置，`prepare` 就地读取，原样留在配方目录 |
| `patches` | 补丁文件、通配符或目录，按声明顺序应用 |
| `submodules` | `git` 来源的子模组；为真时递归检出，见 [cli.md](cli.md#fetch) |
| `prebuilt` | 预制产物来源，与 `build` 并存时由 `--hal` 选择 |
| `release`、`commit` | `prebuilt` 发布的追溯标识，随配方与 crumb 记录 |
| `artifacts` | `prebuilt` 下载清单 `{文件名: sha256}`，配合 `url` 由 `fetch` 逐项下载校验；`kernel-headers.tar.gz` 解包到 `headers/`，`system_dlkm_staging_archive.tar.gz` 解包到 `system_dlkm/` |
| `build` | 编译方式，见下 |

`build` 段字段：

| 字段 | 含义 |
|:--|:--|
| `env` | 追加的环境变量，支持 `{cross}` 与 `{jobs}` |
| `files` | 编译前铺进源码树的文件，每项 `{from, to}`；`from` 先按配方目录、再按 `pantry/<设备>/` 解析 |
| `defconfig` | 先执行的配置目标 |
| `fragments` | Kconfig 片段，在 `defconfig` 之后合并，随后执行 `olddefconfig` |
| `targets` | 随后执行的目标 |
| `modules` | `{list: <清单>}`：按 `modules.dep` 求依赖闭包，平铺成 `lib/modules/<版本>` |
| `kmi` | GKI 符号表列表，构建后核对导出面；若构建树有 `kmi.exports`，其符号名一并计入可用导出 |
| `requires` | 参与本单元指纹的其它原料角色列表，脚本读取别的原料 prepare 产物时声明 |
| `cache` | `true` 时这一单元的编译使用共享 ccache（`cache/`），缺省关闭 |
| `outputs` | 从源码树解出的产物，每项 `{from, to, gzip}`；`to` 省略时沿用来源文件名 |
| `install` | 装进 rootfs 的内容：`modules` 为真时执行 `modules_install`；`tree` 的每项给出 `{from, to}`，来源是目录时整棵铺开，是文件时按 `to` 落位：末字是斜线时铺进该目录并保留原名，否则整条当作落点位置 |
| `make` | 替代的构建命令，缺省为 `make` |
| `script` | 构建脚本，按配方目录、仓库根的顺序解析 |
| `signing_key` | 内核模块签名密钥，写作 `pantry:<相对路径>`，指向设备 pantry 目录内的私钥与同名 `.x509` 证书 |
| `args` | 传给 `build.script` 的参数列表 |
| `soong` | 在 AOSP 树里编译：`stage`、`sources`、`files`、`modules`（每项 `{name, to}`）、`prepare`、`tree`，见 [oven.md](oven.md) |
| `apk` | 框架配置覆盖包：`to`（缺省 `overlay/<角色>.apk`）、`files`（每项 `{from, to}` 附加文件）、`android_jar`、`key`、`cert`（后三项相对 AOSP 树，缺省采用平台测试密钥与 SDK 36 的 `android.jar`） |
| `dkms` | 树外模块：`{kernel: <原料角色>, patches: [<位置>]}`，见下 |
| `kbuild` | Android 树外模块：`{kernel: <原料角色>, modules: [<模块名>], extra: [<角色>]}`，见下 |

`profiles` 定义可选择的构建档：`env` 覆盖 `crumb.kernel_env()` 的缺省构建者与主机，`fragments`
列出该档合并的 Kconfig 片段，片段文件经 `build.files` 或 mix 自动铺入构建目录。mix 把 profile
名称、解析后的环境与片段内容纳入阶段及单元指纹，并把 profile、构建身份与签名证书指纹写入 crumb；
`gloves bake --profile <name>` 选择档位，缺省为 `dev`，配方未声明 `profiles` 时只接受 `dev`。

`build.signing_key` 只接受 `pantry:` 前缀，解析后须位于设备 pantry 目录内并带配套 `.x509` 证书；
私钥权限须在 `0600` 以内，所在目录权限须为 `0700`，否则在开烤前终止。构建环境把私钥与证书位置、
profile 与选中片段列表传给脚本和 kbuild 单元；树外 kbuild 单元继承内核单元的密钥声明，在编译
后逐份签名并核对 `~Module signature appended~` 标记、vermagic 与签名证书。

`build.soong`、`build.apk`、`build.script`、`build.dkms` 与 `build.kbuild` 是五种构建后端，
一个单元只能选用其中一种。`build.script` 另外排斥 make 系字段（`defconfig`、`fragments`、`targets` 与 `make`）：脚本自己完成配置、编译与安装，`modules` 仍可按清单从脚本产出的源码树收集模块，`outputs` 照常收集产物。脚本内容计入单元与阶段指纹，
改一行脚本即重做 mix。脚本运行时，调用方的环境继续可见（`cargo`、`rustup` 与 NDK 靠 `HOME`、
`CARGO_HOME`、`ANDROID_NDK_HOME` 定位各自的组件），配方 `env` 里定下的值与 `mix` 注入的可复现
变量覆盖调用方那一份。EDK2 固件使用这条途径，脚本为 `tools/host/qcom/edk2-build.sh`；
Skyward 的脚本为 `recipe/dby-w09/skyward/build.sh`；GKI 预编译内核的混合构建脚本为
`tools/host/qcom/gki-mixed-build.sh`，该脚本把官方 system_dlkm 的导出符号与 CRC 并入混合
构建输入，并收集官方模块替换同名本地产物。

`build.dkms` 交叉编译树外模块：发行方内核保持预编译，板级差异落在七个树外包与一棵设备树。
包目录（`source: local` 的 `path`）固定提供 `dkms.conf`（包名、版本与模块清单）与 `Makefile`
（`obj-m` 入口），另可放可选的 `sources` 来源清单。清单每行两列：「内核源码位置 包内落点」；
落点写 `.` 表示按原位置复制到包根，单文件与整棵目录按同一份清单处理。驱动源码每轮从 `kernel`
指向的内核原料读取，`patches` 里的板级补丁叠在这份副本上，补丁是驱动改动的单一来源。补丁按
git apply 的 pathspec 应用，树外构建中排除 `*.yaml`、`**/Kconfig` 与 `**/Makefile`，这些登记段
与绑定文档在树外步骤中跳过。

编译对内核原料的构建树进行：那棵树先由配方里的 `modules_prepare` 目标准备，`.config`、
`Module.symvers` 与 `localversion` 文件来自发行版头文件包，模块头的版本串与导出符号因此与设备
上运行的内核一致。产物分两处：`.ko` 装进 `/usr/lib/modules/<版本>/updates/dkms/`，清掉编译中间
物的包源码装进 `/usr/src/<包名>-<版本>/`。设备侧安装 `dkms` 与内核头之后，首次启动把源码树
登记进 DKMS 的库，内核包升版时由 dkms 钩子为每个新内核重编一遍。构建过程与指纹细节见
[oven.md](oven.md)。

```yaml
    dkms-panel:
      version: "1.0"
      source: local
      path: recipe/dby-w09/archlinux/dkms/dby-w09-panel
      build:
        cache: true
        dkms: {kernel: kernel, patches: [patches/0006-drm-panel-nt36523-add-dby-w09.patch]}
```

`dkms` 字段：

| 字段 | 含义 |
|:--|:--|
| `kernel` | 提供模块头与驱动源码的内核原料角色，须是已声明的另一条原料 |
| `patches` | 叠在获取的源码上的板级补丁，位置相对配方目录，接受通配符；内容计入单元指纹 |

`build.kbuild` 编译 Android 侧树外模块：模块目录 `src/` 里放 kbuild `Makefile` 与源码，
编译对同一配方里的内核构建树执行 `make -C <内核构建树> M=<模块树> modules`，复用该树的
`Module.symvers`。`modules` 列出期望产出的 `.ko` 名（不含扩展名），缺项时终止；省略时
收集全部 `.ko`。`extra` 引用其他 kbuild 角色的 `Module.symvers`，供给跨模块导出符号。
每个单元的产物落在 `mix/artifacts/<角色>/modules/`，同一配方的全部 kbuild 单元再由 mix
汇总到 `mix/artifacts/dlkm/modules/lib/modules/<版本>/`，生成 `depmod` 索引与 `modules.load`，
供下游配方的 `vendor_dlkm` 切片使用。

kbuild 单元的产物按内核版本与单元输入指纹缓存到
`pantry/<设备>/kernel-module/<内核版本>/<指纹>/<角色>/`，同版本、同输入指纹的后续编译直接
复用该预制目录；切换内核代际、改模块源码、内核配置或签名密钥都会换用新的缓存目录。缓存
元数据记录模块清单与目录内容指纹，命中时先核对目录内容再铺进 `mix/artifacts/<角色>/modules/`。

内核补丁目录里的 `series` 是清单：每行一个补丁文件名，行尾用 `# kind:` 标注这条补丁与内核源码的
耦合层次，取值为 `dt`、`new-driver`、`driver-patch`、`core`、`diag`，多重性质用 `+` 连接。
`just kinds` 按层次计数，`just kinds --profile release` 在诊断补丁仍然留在目录里时终止。判定依据
与各层次的含义见 `tools/host/patch-kinds.py` 的说明。

### pantry

`inputs.pantry` 列出要由 `gloves fetch` 抽取的二进制材料，条目按声明顺序处理。pantry 按材料类别分层：手工来源放在 `raw/`，派生材料按 `firmware/`、`gsi/`、`hal/`、`selinux/`、`config/`、`ramdisk/`、`packages/`、`emulator/` 与 `kernel-module/` 归位；各系统私有材料嵌在对应类别下的 `<系统>/` 子目录。配方用显式 `target` 指定输出位置，`pantry/<设备>/<id>` 只作缺省位置。步骤指纹按系统存放在 `pantry/<设备>/.state/<系统>/<id>.json`，同设备多套配方共用 pantry 时同 id 条目互不覆盖。

条目字段：

| 字段 | 含义 |
|:--|:--|
| `id` | 条目名，同时是缺省的输出位置 `pantry/<设备>/<id>` |
| `from` | 材料来源，写成 `<前缀>:<参数>`，见下表 |
| `steps` | 抽取步骤列表，见下表；目录来源带步骤时终止 |
| `target` | 输出位置，相对 `pantry/<设备>/`；末尾带斜线表示目录，内容合并进去；缺省采用 `id` |
| `hash` | 单个文件的校验值，格式为 `<算法>:<值>` |
| `tree` | 目录的校验值，格式为 `sha256:<值>` |

`from` 前缀：

| 前缀 | 含义 |
|:--|:--|
| `file:` | 本地文件，按内容自动识别为归档、OTA、ramdisk 或镜像；写入 `target` 之前可接 `steps` |
| `dir:` | 本地目录，整棵作为产物，铺进 `target` |
| `archive:` | tar 或 zip 归档，配合 `extract` 的 `member` 提取成员 |
| `partition:` | 分区镜像，目录来自 `inputs.material.images` |
| `edl:` | EDL 备份目录，目录来自 `inputs.material.edl` |
| `ota:` | OTA 包或 `payload.bin`，目录来自 `inputs.material.ota` |
| `host:` | 主机固件目录，缺省 `/usr/lib/firmware`，目录来自 `inputs.material.host` |
| `upstream:` | 上游文件，按 `inputs.material.upstream` 的基地址下载，缓存在 `pantry/<设备>/.cache/upstream/` |

`file:<id>` 与 `dir:<id>` 还可用在前面已声明的条目上，引用那条目的产物；这类引用须排在产出者
之后。

`steps` 的每项给出 `op` 与其他参数，前一步的产物作为下一步的输入：

| `op` | 适用材料 | 参数 |
|:--|:--|:--|
| `extract` | 归档、ramdisk、OTA、镜像 | 归档与 ramdisk 用 `member`，OTA 用 `partition`，镜像用 `path`（镜像内的文件位置） |
| `elf` | ELF 文件 | `symbol`，按符号的 `st_value` 与 `st_size` 读取数据 |
| `carve` | 普通文件 | `magic`（可选定位标记）、`offset`（相对标记起点）、`length`（正整数） |
| `raw` | 任意文件 | `offset`（非负整数）、`length`（正整数） |
| `inflate` | 压缩文件 | 无参数；按魔数识别 zstd、xz、gzip 与 bzip2，普通文件原样传递 |
| `bootimg` | Android boot 镜像 | `member` 可选；省略时输出 ramdisk 供后续 `extract` 使用 |
| `command` | 任意文件 | `run`（argv 列表）、`args`；占位符 `{in}`、`{out}`、`{aux:<材料 id>}` |

成品的跳过判定按 `pantry/<设备>/.state/<系统>/<id>.json` 的步骤指纹进行，`prepare` 开烤前同样核对这份
记录；记录缺失或引用内容相异时提示先执行 `gloves fetch`。

### 占位值

同型号设备之间相异的量（蓝牙地址、触摸校准、面板批次参数）在源码树里写成占位值，
`inputs.placeholders` 声明它们的键、占位值与落点：

```yaml
inputs:
  placeholders:
    - key: bd-address
      prompt: 蓝牙控制器地址（oeminfo 的 MAC 记录，小端字节序）
      placeholder: "01 00 00 00 00 02"
      files:
        - arch/arm64/boot/dts/qcom/sm8250-huawei-dby-w09.dts
```

| 字段 | 含义 |
|:--|:--|
| `key` | 键名，与 `--answer <键>=<值>` 同名 |
| `placeholder` | 源码树里的占位值原文，替换时按原字节匹配；取值写成设备树里的字节文本，省略方括号 |
| `files` | 落点文件，相对源码树根 |
| `prompt` | 交互式询问时的提示语，缺省采用 `key` |

开烤前一次解析：`--answer` 给出时直接使用，交互式终端上提示后询问，其余情况在编译之前终止；
取值与占位值相同时亦终止。替换只作用于 `files` 声明的文件，落点文件缺失即终止；取值计入 mix
的输入指纹与 crumb，换一个地址便会重新生成镜像。

## slices

每项是一片成品。`format` 可写 `fit`、`ext4`、`f2fs`、`vfat`、`image`、`android-boot`、`edk2`、
`vendor_boot`、`dtbo`、`vbmeta`、`super`，或写 `@<键>` 从 `rootfs.options` 中同名的 `choice`
交互项读取结果。打包步骤与复用判定见 [oven.md](oven.md)。

通用字段：

| 字段 | 含义 |
|:--|:--|
| `name` | 切片名，也是 loaf 内的目录名 |
| `format` | 切片格式，见上 |
| `slots` | 写 `ab` 时展开为 `<name>_a`、`<name>_b` 两片；其余写法终止 |
| `source` | 内容来源，见下；`ext4`、`f2fs`、`vfat`、`image` 切片需要此项 |
| `size` | 镜像尺寸，如 `16M`、`8G`；文件系统镜像缺省 `512M`；写 `auto` 时由内容推算（带 `file_contexts` 的 ext4 与 `vfat` 支持）；与 `margin` 互斥 |
| `margin` | 相对来源镜像尺寸的余量，`10%` 或 `128M`；仅 `super` 切片与成员使用 |
| `label` | 文件系统卷标，上限 16 字节 |
| `files` | `vfat` 的逐条补入：每项 `{from, to}`，`to` 写成镜像内的相对位置；`from` 的写法与单文件来源相同 |
| `avb` | 为 payload 附加 AVB footer，见下 |
| `erase_footer` | 去掉来源镜像尾部的 AVB footer；仅 `image` 切片与 `super` 成员使用 |

`avb` 字段：

| 字段 | 含义 |
|:--|:--|
| `partition` | 分区名，缺省采用切片名去掉 `_a`、`_b` 槽位后缀 |
| `size` | 分区容量；缺省采用 `hardware.partitions` 里的同名项 |
| `algorithm` | 签名算法；缺省采用 `stamp.algorithm`，两处都缺失时为 `NONE`（只算哈希） |
| `key` | 签名密钥；缺省采用 `stamp` 段的密钥 |
| `rollback_index` | 回滚号，整数 |

`avb` 只适用于 `image`、`android-boot`、`vendor_boot`、`dtbo`、`ext4`、`f2fs`。镜像类切片交
`avbtool add_hash_footer`，`ext4` 与 `f2fs` 交 `add_hashtree_footer`；`stamp` 段配套存在
`*_pkmd.bin` 时以 `--public_key_metadata` 一并写进 footer 的 vbmeta blob。

`source` 的显式引用有五种：`@rootfs` 指 mix 组装的根文件系统，`@ramdisk@`（可写
`@ramdisk:lz4`）指 bake 合成的归档，`@ingredient:<角色>[/<成员>]` 指原料目录，
`@slice:<名>` 指前面已产出的 payload，`@artifacts:<设备>/<系统>@` 指另一份配方 mix 阶段的
产物目录。最后一种让一份载荷复用另一份配方编出来的内核一类产物，被引用的配方须写进
`depends`，归属只在一处声明；bake 先自动执行依赖配方的阶段（无 `slices` 时止于 `mix`），
依赖的输入指纹未变时沿用已有产物。单文件来源的 `file:` 先在
`pantry/<设备>/` 查找，其次按仓库根查找；目录来源可以写 `@rootfs`、`file:` 或 `dir:`，其余
写法按配方目录解析。

`vfat` 与 `ext4`、`f2fs` 一样以目录为来源，`source` 也可以写 `file:` 或 `dir:`，按
`pantry/<设备>/`、仓库根的顺序定位一棵树。`file:`、`dir:` 以外的 pantry 前缀属于 `inputs.pantry`
条目的 `from` 字段，切片来源只接受 `file:` 与 `dir:`。

路径标记在各段的文本字段里通用：`@artifacts@`、`@prepare@`、`@mix@`、`@vendor@`、`@recipe@`、
`@device@`、`@system@`。

### android-boot

`android-boot` 切片交给 `mkbootimg`，需要 `header_version` 与 `kernel`：

| 字段 | 含义 |
|:--|:--|
| `header_version` | 头部版本，原样传给 `mkbootimg` |
| `kernel`、`ramdisk`、`second`、`dtb` | 各占一段；`kernel` 须给出，其余可选 |
| `cmdline`、`cmdline_files` | 内核命令行；`cmdline` 写字符串，`cmdline_files` 写文件列表，按声明顺序拼接并逐行去掉 `#` 注释；两者同时出现时以 `cmdline_files` 为准 |
| `os_version`、`os_patch_level`、`pagesize` | 头部文本字段 |
| `base`、`kernel_offset`、`ramdisk_offset`、`second_offset`、`tags_offset`、`dtb_offset` | 头部地址，逐项交给 mkbootimg 的同名选项，写法与 `0x8000` 一致；`dtb_offset` 只用于头版本 2 及以上 |

段字段可以写成 `{from, gzip, level}` 映射：`gzip: true` 时先在阶段目录里以固定时间戳压缩再写进
头部，`level` 缺省 9，取值 0 到 9。ABL 解压内核段，原厂 recovery 链的内核为一份 gzip 流，因此
换内核时照这个形态写。头部地址缺省跟随 mkbootimg 的缺省基址；厂商镜像把 `base` 写成 0、各段
写成绝对偏移时，按原值写进配方就能得到同一组地址。

### vendor_boot

`vendor_boot` 切片同样交给 `mkbootimg`，需要 `header_version` 与 `dtb` 列表：

| 字段 | 含义 |
|:--|:--|
| `header_version` | 头部版本 |
| `dtb` | 设备树文件或映射列表，按声明顺序拼成一整块写入 dtb 段 |
| `ramdisk` | vendor ramdisk 归档；目录来源须先写进 `ramdisk` 段再引用 |
| `vendor_cmdline` | vendor 命令行文本 |
| `vendor_bootconfig` | bootconfig 文件或文件列表，按顺序拼接并去掉 `#` 注释与空行后写入 bootconfig 段 |
| `os_version`、`os_patch_level`、`pagesize` | 头部文本字段 |

### dtbo

`dtbo` 切片由 `mkdtboimg create` 生成覆盖表：`dtb` 为设备树列表，按声明顺序写入；`page_size`
为页大小，缺省 4096，须与引导链读取覆盖表时的数值一致。

### vbmeta

`vbmeta` 切片由 `avbtool make_vbmeta_image` 生成：

| 字段 | 含义 |
|:--|:--|
| `chain` | 收录哪些切片的描述符，写 `@slice:<名>` 列表；槽位切片按槽位对称解析（`vbmeta_a` 的 `@slice:boot` 指向 `boot_a`） |
| `flags` | 头部 flags，整数 |
| `props` | 头部属性表，映射 |
| `algorithm` | 签名算法，缺省采用 `stamp.algorithm` |
| `key` | 签名密钥，缺省采用 `stamp` 段的密钥 |
| `rollback_index` | 回滚号，整数 |

### super

`super` 切片拼 liblp 元数据与子分区，需要 `members` 列表：

| 字段 | 含义 |
|:--|:--|
| `partition` | 成员分区名，彼此相异 |
| `group` | 所属组，缺省 `main` |
| `source` | 成员来源，写法与切片 `source` 相同 |
| `size` | 成员容量；省略时按来源镜像字节数与 `margin` 推算 |
| `margin` | 成员余量，`10%` 或 `128M`；省略时采用切片级 `margin`，两者都省略时用 `10%` 与 `128M` 中较大者 |
| `readonly` | 布尔值，缺省 `true`；写 `false` 时设备上的 dm 设备可写，配合手动 remount 推送文件，发布载荷前恢复缺省值 |
| `erase_footer` | 写入成员前去掉来源镜像尾部的 AVB footer |

成员尺寸省略时按来源镜像的实际字节数向上取整到 4 KiB，再加余量与重新附加 hashtree 的开销；
`super` 容量上限来自 `hardware.partitions.super`，推算结果超出上限时终止。`super` 切片自身的
`size` 写死时以声明值为准，`margin` 作用于全部未显式声明 `size` 的成员。

### image

`image` 切片按 `source` 原样写入 payload；声明 `erase_footer` 时先经 `avbtool erase_footer` 去掉
尾部 footer，成员或切片尺寸按去掉 footer 后的字节数计算。

### fit

`fit` 切片由 `mkimage` 生成：`its` 为模板文件，`data` 为 incbin 部件列表，每项
`{name, from, gzip, level}`。`from` 的写法与单文件来源相同；`gzip: true` 时以 `mtime=0` 压缩，
`level` 缺省 1。

### edk2

`edk2` 切片由 `mkbootimg` 拼成引导镜像：

| 字段 | 含义 |
|:--|:--|
| `fd`、`bootshim`、`dtb` | 固件卷、BootShim 与设备树，三者均须给出 |
| `header_version` | 头版本，只接受 `1` 与 `2`，缺省 `1` |
| `cmdline`、`os_version`、`os_patch_level`、`pagesize` | 头部文本字段；`pagesize` 缺省 2048 |

`bootshim` 接 `fd` 经 `mtime=0` 的 gzip 压缩，ramdisk 段留一个空行文件。头版本 1 把 `dtb` 的
字节接在 gzip 流之后；头版本 2 把 `dtb` 写进独立 dtb 段（`mkbootimg --dtb`）。头部地址沿用
mkbootimg 的缺省基址、三个偏移均为 0；页大小缺省 2048。DBY-W09 的 `boot` 分区只认头版本 2，
写错版本时 ABL 报识别失败并落入 fastboot；当前 DBY-W09 的 `edk2`、`woa`、`skyward` 配方
均显式声明 `header_version: 2`。`recovery` 分区的接受范围待实机复核，改动前按配方现值处理。
该格式没有 AVB footer 的位置，
`avb` 段对它报错；payload 末尾按 4096 字节扇区补齐零字节，便于 EDL 与 fastboot 写入。

### ext4 与 f2fs

`ext4` 与 `f2fs` 切片以目录为 `source`，`size` 缺省 `512M`。带 SELinux 标签的 ext4 另写
`file_contexts`、可选的 `labels` 与 `mount`：`file_contexts` 是 e2fsdroid 读取的上下文文件，
`labels` 是 `路径<TAB>标签` 线性表（可选），`mount` 为 e2fsdroid 的挂载点，须为绝对路径，
当前只支持 `/vendor`。带 `file_contexts` 的 ext4 写 `size: auto` 时按内容加 6 MiB 余量与每个
文件的块尾浪费推算，下限 32 MiB。

### vfat

`vfat` 切片以目录为 `source`，或用 `files` 逐条补入单个文件；两项至少声明一项。镜像用
`mkfs.vfat -F 32 --invariant` 创建、用 `mcopy` 写入。卷 ID 与引导扇区的保留字段由
`--invariant` 定住；打包前先把来源树复制成副本，副本内所有条目的 mtime 统一为
`max(SOURCE_DATE_EPOCH, FAT_EPOCH)`（`FAT_EPOCH` 为 1980-01-01T00:00:00Z），再按名称排序写入，
同一份来源因此得到同一串字节。`size: auto` 按内容加 16 MiB 余量与每个文件的簇尾浪费推算，
下限 64 MiB。

多套系统共用的 ESP 用 serve 的 `sync` 步骤写，配方里声明 `esp` 段，见
[esp 与 depends](#esp-与-depends)。整片镜像一次写入会覆盖其他系统放入的文件，因此仅在分区尚无
文件系统时使用 `gloves serve --init-esp` 建立一次。

ESP 里既有发行方准备的文件、又有本仓库刚打包的引导镜像时，用 `files` 逐条补入，`from` 可写
`@slice:<名>` 引用本次构建的 payload；`source` 与 `files` 声明其中一项即可。只有 `files` 时
镜像里的顶层目录按 `to` 的层级建出。两条来源重名时以 `files` 为准，声明顺序也是写入顺序。

## ramdisk

首阶段 ramdisk 由这一段合成，产物是 bake 目录下的 `ramdisk.cpio<后缀>`，切片以 `@ramdisk@`
引用；`compress` 定下的形态与切片显式引用的形态各产一份：

| 字段 | 含义 |
|:--|:--|
| `base` | 既有 ramdisk 归档（gzip 或 lz4 的 cpio），先整份解开铺进根再叠其余各项；写了它时 `init` 与 `dirs` 可以省去 |
| `init` | 首阶段静态 init，按配方目录再按 `pantry/<设备>/` 解析；未写 `base` 时必填 |
| `dirs` | 挂载点清单文件，每行一个相对位置；未写 `base` 时必填 |
| `files` | 逐项文件，`{from, to, mode}`，`mode` 省略为 0644 |
| `modules` | 采用哪条原料的 `modules/` 产物（写角色名）；或写 `{from, list}` 从一处模块树按本配方的清单求闭包 |
| `overlay` | 覆盖层目录或目录列表，按顺序整体合入根 |
| `debug` | `{marker, prop}`：空标记文件与 `adb_debug.prop` 成对写入；`prop` 必填，`marker` 缺省 `force_debuggable` |
| `compress` | ramdisk 归档的缺省压缩形态：`gzip`、`lz4`（legacy 帧）或 `none`，缺省 `gzip` |

`modules` 写映射时，`from` 指向一棵模块树（`lib/modules` 的上一层，或唯一的版本目录本身），
`list` 指向本配方的模块清单：依赖按那棵树的 `modules.dep` 补齐，只收闭包里的 `.ko`，索引
文件照搬，`modules.load` 与 `modules.load.recovery` 按闭包顺序重写。恢复模式的 init 按
`modules.load.recovery` 加载模块，名单之外的驱动因此留在镜像之外。

底座归档的压缩形态按字节判定，解包交给 `cpio`，权限位按归档记录恢复：厂商首段 ramdisk 里的
`e2fsck` 这类可执行文件因此照旧可执行。整棵树的 mtime 归一到 `SOURCE_DATE_EPOCH`，cpio 用
`--reproducible` 收集，同一份输入得到同一串字节。

## esp 与 depends

`depends` 同时承担两件事：`@artifacts:<配方>@` 引用的配方在父配方进入 `mix` 前自动烘烤，
输入指纹未变时沿用已有阶段产物；`esp` 表按它查找共享表文本。一块 ESP 常常由多套系统共用：
引导固件放启动配置，Android 放 `boot.img`，Windows 放
`/EFI/`。表的归属写在引导固件那一侧的配方目录（`esp.yaml`），其余配方只声明自己要写的
条目，引用那份表。表的解析顺序：先看 `esp.table`；其次看 `depends` 里哪个配方带
`esp.yaml`；最后看本配方目录下的 `esp.yaml`。仅用于查找表的依赖不参与自动烘烤。

```yaml
# recipe/<设备>/edk2/esp.yaml
schema: 1
partition: esp
volume: ESP
capacity: 512M
default_mode: replace
owners:
  - {prefix: /simpleinit.uefi.cfg, system: edk2}
  - {prefix: /EFI/, system: woa}
  - {prefix: /aosp/, system: aosp16}
```

| 字段 | 含义 |
|:--|:--|
| `schema` | 表格式版本，当前为 `1` |
| `partition` | GPT 里的分区名，serve 按它求偏移与 LUN |
| `volume` | 卷标，读回设备内容时核对（FAT 的 11 字节上限） |
| `capacity` | 分区容量，须与设备上的分区长度一致且为 4096 的整数倍 |
| `default_mode` | 条目缺省的写入方式，`replace`、`keep` 或 `merge`，缺省 `replace` |
| `owners` | 位置归属：`prefix` 以 `/` 结尾表示整个目录，否则是单个文件；匹配时选用最长的一条，同一前缀只能登记一次 |

配方一侧：

```yaml
depends: [<设备>/edk2]
esp:
  entries:
    - {to: /aosp/boot.img, from: "@slice:android_boot"}
```

| 字段 | 含义 |
|:--|:--|
| `esp.table` | 表的落点，按配方目录再按仓库根解析；缺省时按 `depends` 或本配方目录查找 |
| `esp.entries[].to` | 卷内的绝对文件位置，须落在 `owners` 登记的范围内，且归本系统 |
| `esp.entries[].from` | 来源：`@slice:<名>` 引用本次 loaf 的切片，`pantry:<对象>` 读取 pantry 里的文件，其余按配方目录解析 |
| `esp.entries[].mode` | `replace` 每次覆盖；`keep` 只在设备上缺这份文件时写入；`merge` 按 SimpleInit 配置结构合并，缺省采用表的 `default_mode` |

`keep` 与 `merge` 都用于设备侧会自己改写的文件。`keep` 只在设备缺少该文件时写入；`merge`
解析两边的花括号块与键值赋值，保留设备侧已有取值、注释与新增块，仅追加仓库文件中设备缺少
的键路径，解析失败或标量与块冲突时终止并提示 `--replace`。`SimpleInit` 的运行时配置
`simpleinit.uefi.cfg` 采用 `merge`：菜单与默认项保存在 esp 上，设备侧的调整跨轮保留，仓库
新增菜单项自动补齐；`gloves serve --replace` 以仓库文件直接覆盖设备文件，用于重置。

归属冲突在开写之前报出：两个系统登记同一个前缀、条目落在别人的前缀里、条目引用了未声明
的切片、表里的容量与设备分区长度相异，四种情形都终止，设备上保持原状。

## vendor

`vendor` 段把分散的来源铺成一棵 `/vendor` 树，并同时生成 `file_contexts` 与 `labels` 映射；
产出位于 `mix/vendor/`，切片用 `@vendor@/tree`、`@vendor@/file_contexts`、`@vendor@/labels`
引用：

| 字段 | 含义 |
|:--|:--|
| `mount` | 只能是 `/vendor`：基础标签来自 vendor 策略里的类型名 |
| `roots` | 「名字: 目录」映射，来源可写 `pantry:<相对位置>`、`ingredient:<角色>`、`material:<键>`、`@artifacts/<角色>`、`@mix`、`@prepare` 或配方相对位置 |
| `lists` | 每项 `{list, roots}`：清单每行「路径 标签 [来源根]」，末字符是 `/` 的条目按目录建出；`roots` 省略时按 `roots` 段的声明顺序查找 |
| `files` | 每项 `{from, to, label}`：逐项铺一个文件；`append: true` 表示追加到同名目标 |
| `trees` | 每项 `{from, to, label, list}`：铺一棵目录；`list` 给出相对位置清单时只提取其中几项（末字符 `/` 表示整目录）；`from` 写一组根时按同一目标合并，单文件采用第一个命中的根、目录采用并集 |
| `globs` | 每项 `{from, pattern, to, label}`：按通配符提取目录里的几个文件，文件名保持原样 |
| `links` | 每项 `{to, target, label}`：指向设备活动目录的符号链接 |

`roots` 里的 `pantry:` 指向 `pantry/<设备>/` 下的位置；`@artifacts/<角色>` 指本轮 mix 的自编
产物根，选 `prebuilt` 时换成该角色的预制目录；`@artifacts:<配方>@/<角色>` 指依赖配方的产物根；
其余没有前缀的写法先按配方目录解析，再按 `pantry/<设备>/` 解析。清单里的来源根按 `lists.roots` 给出的顺序选用第一个命中的文件，第三列
写了名字时只在该根下查找。产出写入 `mix/vendor/`，三项内容的指纹写进 mix crumb 的 `vendor`
字段，bake 仅凭这些值判定复用。

## rootfs

| 字段 | 含义 |
|:--|:--|
| `base` | 基础原料角色名，使用其 `prepare` 产物 |
| `packages` | 要安装的包 |
| `files` | 覆盖目录，相对配方目录 |
| `enable` | 要启用的 systemd 单元 |
| `mask` | 要屏蔽的 systemd 单元 |
| `mirrors` | pacman 仓库镜像地址列表，缺省 `https://mirrors.tuna.tsinghua.edu.cn/archlinuxarm/aarch64` |
| `repos` | 启用的仓库列表，缺省 `core`、`extra`；镜像地址按仓库逐个拼出 `Server` |
| `options` | 交互项列表，见下 |

`options` 每项的字段：

| 字段 | 含义 |
|:--|:--|
| `key` | 键名，与 `--answer <键>=<值>` 同名 |
| `type` | `choice`、`text`、`confirm` 或 `password` |
| `prompt` | 交互提问语 |
| `choices` | `choice` 类型须给出非空候选列表 |
| `default` | 缺省取值，`choice` 的缺省值须在 `choices` 内 |
| `packages` | `choice` 类型的映射：选中某个候选项时额外安装的包列表 |
| `when` | 仅在指定的前序答案成立时启用；写单个键名或键名列表 |
| `account` | `password` 类型的目标账号，缺省采用 `key`；写 `user` 表示新建的普通用户 |

`password` 项的结果仅停留在内存，其取值在交互终端上输入两次，或由 `--passwords` 给出的
`账号:crypt哈希` 文件提供；其余类型的结果写入 `out/oven/<配方>/mix/answers.json`，参与阶段
指纹。留空的密码项让对应账号保持锁定。`create_user`、`user_name` 与 `sudo` 是新建普通用户的
交互项：`create_user` 为真时按 `user_name` 执行 `useradd`，`sudo` 为真时加入 `wheel` 组并写
sudo 规则；`password` 项的 `account: user` 指向这个新用户。

Linux 侧运行仓库里的发行版内核，`packages` 里同时写 `linux-aarch64` 与
`linux-aarch64-headers`：前者提供设备上的内核与 initramfs，后者定下树外包的模块头。
`mix` 在铺树外包之前核对两边版本串，相异时终止并提示同步内核原料与头文件材料。

## 内核模块签名

内核配方通过 `inputs.ingredient.<角色>.build.signing_key` 指定模块签名密钥，例如
`dby-w09/ACK-6.18-Loaf` 的 `pantry:keys/cowave-fall/kernel-signing.pem`。配方目录只保存
引用，密钥与同名 `.x509` 证书位于 `pantry/<设备>/keys/cowave-fall/`，目录权限 `0700`，
私钥权限 `0600`，证书可由 `openssl x509 -in <证书> -noout -subject` 查看。密钥正文不进入配方、
日志、crumb 或 loaf 记录；crumb 记录私钥与证书的 SHA256 摘要，作为 mix 与 kbuild 单元的
指纹输入。签名构建参数包含 `CONFIG_MODULE_SIG=y`、`CONFIG_MODULE_SIG_ALL=y`、
`CONFIG_MODULE_SIG_FORCE=y`、`CONFIG_MODULE_SIG_HASH="sha256"`、`CONFIG_MODULE_SIG_KEY`
与空的保护名单。

## stamp

`stamp` 段声明 AVB 与 crumb 签名共用的印章：

```yaml
stamp:
  key_id: avb
  algorithm: SHA256_RSA2048
```

| 字段 | 含义 |
|:--|:--|
| `key_id` | 密钥名，缺省 `avb` |
| `algorithm` | 签名算法，只接受签名算法，拒绝 `NONE` |

密钥放在 `pantry/<设备>/keys/avb.pem`，多套写 `avb-<名字>.pem`；同目录可放配套的
`avb_pkmd.bin` 或 `avb-<名字>_pkmd.bin` 作为 public key metadata，存在时由 `avbtool` 写入
vbmeta blob。私钥权限须在 `0600` 以内，宽于 `0600` 时终止。

## serve

`serve` 段按通道分节，每节是一串有序步骤；`gloves serve` 一次只执行一节。`serve` 段顶层的
`loader` 是 EDL 的 Firehose programmer：程序依次在 `pantry/<设备>/`、`inputs.material.images`
指向的目录与仓库根查找。通道分节之外的键只允许 `loader`。

```yaml
serve:
  loader: Huawei865870_devprg.elf
  edl:
    - {flash: super, partition: "super:metadata"}
    - {flash: vendor, partition: "super:vendor"}
    - {reboot: system}
  fastboot:
    - {boot: fit, addr: "0xa6000000", staging: staging, staging_size: "255M",
       cmdline: cmdline, bootconfig: [bootconfig],
       env_part: reserved1, env_size: "0x1f000"}
```

每步恰好声明一项动作。`fastboot` 通道支持 `flash`、`erase`、`set_active`、`reboot` 与 `boot`；
`edl` 通道支持 `flash`、`erase`、`sync` 与 `reboot`。

| 动作 | 字段与限制 |
|:--|:--|
| `flash` | `flash: <切片名或固件文件>`、`partition: <物理分区>`；`partition` 写 `super:<逻辑分区>` 或 `super:metadata` 时只适用于 `edl` 通道；`disable_verification` 为布尔值，只适用于 `fastboot` 通道 |
| `erase` | `erase: <物理分区>`，只能指向物理分区；`erase: misc` 用于复位前抹掉 BCB |
| `set_active` | `set_active: a` 或 `b` |
| `reboot` | `reboot` 的目标随通道而定：`fastboot` 接受 `system`、`bootloader`、`recovery`、`fastbootd`，`edl` 只接受 `system` |
| `sync` | `sync: <表里的分区名>`，只适用于 `edl` 通道；写 ESP 的差异条目，见下 |
| `boot` | `boot: <切片名或固件文件>`、`addr`（FIT 读入点，必填）、`staging`（物理暂存分区，必填）、`staging_size`（可选）、`cmdline`、`bootconfig`（至少一项）、`env_part` 与 `env_size`（成对出现）、`block_size`（缺省 4096）、`chunk_blocks`（缺省 8192） |

`sync` 是 ESP 的差异写，参数写表里的分区名（例如 `{sync: esp}`）。它读回设备上的整块 FAT32，
把本配方条目与表所在配方显式登记的条目（例如 edk2 的 `/simpleinit.uefi.cfg`）用 `mcopy`
写进读回的副本，逐 4 KiB 比较之后只回写变更段，每段写完即回读比对。
写序为数据区、FAT、引导扇区：掉电时 FAT 仅指向已经写入的内容，最坏结果是本系统的文件内容
不完整，下一次 `sync` 按差异补齐；其他系统的文件保持原样。变更段超过 32 段或写入量超过分区
的七成时改为整片写入，那一次的字节与逐段写相同。读回的分区无法识别为 FAT32 时终止并提示用
`gloves serve <loaf> --init-esp` 建立整片分区；卷标与表里的 `volume` 不符时终止并提示核对设备上
的同一份分区表。`--init-esp` 抹掉整块分区重建 FAT32；`--replace` 以来源文件直接覆盖 `keep`
与 `merge` 条目在设备上的同名文件。

`flash` 与 `boot` 的来源按名称依次查找：先查本次 loaf 里的切片名，未命中时按配方目录、再按
`pantry/<设备>/` 解析成固件文件。原厂分区镜像（例如 ABL 做 AVB 校验的 `ramdisk`）因此可以
原样留在 pantry；同名时以本次烤出的产物为准。

`boot` 步骤经 U-Boot 的 fastboot 写入暂存分区再读回内存执行 `bootm`。内核命令行来自 `cmdline`
与 `bootconfig` 列出的文件，`bootm` 仅从环境变量 `bootargs` 读取命令行，FIT 配置里的
`bootargs` 保持原样。U-Boot 菜单的自启动路径（`bootcmd` → `bootmenu` → `boot_android`）同样
经环境变量传递命令行，板上持久的那份为环境分区里的镜像（`preboot` 用 `env import -c` 导入
`bootargs`）。声明 `env_part` 与 `env_size` 时，下发会在读回与 `bootm` 之间用 `mkenvimage`
生成只含 `bootargs` 一项的环境镜像并写进该分区，复位后的自启动与本次下发使用同一份参数；省略
这两项时自启动沿用板上已有的环境变量。`env_size` 须与 U-Boot 的 `env_load_size` 一致，否则
板上校验 CRC 失败并回落到默认环境。

`super:<逻辑分区>` 只覆盖该分区的 extent，写入前读出 `super` 开头的元数据并交给 `lpdump`
解算位置。`super:metadata` 只写开头的 132 KiB 元数据区，写入前比较设备与本地产物的成员布局，
布局一致才写入，因此成员尺寸变化时终止并提示改为整片写 `super`；成员在 `slices` 里声明固定
`size` 时布局跨轮稳定，元数据局部写可以长期使用。

## taste

`taste` 段在设备上执行验收检查：

| 字段 | 含义 |
|:--|:--|
| `transport` | `adb` 或 `ssh-usb-ecm` |
| `host` | `ssh-usb-ecm` 的主机地址，缺省 `10.0.0.2` |
| `user` | `ssh-usb-ecm` 的登录账号，缺省 `root` |
| `checks` | 非空检查项列表，`name` 彼此相异 |

每项检查给出 `name`、`run`、`timeout` 与一项期望：

| 字段 | 含义 |
|:--|:--|
| `name` | 检查项名，与 `--check <名>` 同名 |
| `run` | 设备上执行的命令，须为非空字符串 |
| `timeout` | 单项超时秒数，正整数，缺省 30 |
| `expect` | 期望输出：去除首尾空白后的完整输出与给定值相等 |
| `expect_contains` | 期望输出包含给定子串 |
| `expect_nonempty` | 只接受 `true`，检查输出在去除空白后非空 |

三项期望恰好声明一项，其余字段均拒绝。命令非零退出或超时记为失败，其余检查继续执行；
退出码按是否存在失败给出。
