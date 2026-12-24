# 配方

更新时间：2026-12-24 19:20 +08:00

一份配方对应一台设备上的一个系统，文件位于 `recipe/<设备>/<系统>/recipe.yaml`，全名写作 `<设备>/<系统>`。字段与行为以本文为准；阶段与产物布局见 [oven.md](oven.md)。

顶层字段：

| 字段 | 含义 |
|:--|:--|
| `schema` | 格式版本，当前版本 `1` |
| `device` | 设备代号，仅接受单一位置分量 |
| `system` | 系统名，仅接受单一位置分量 |
| `description` | 一句话说明 |
| `stages` | 阶段范围，取四阶段的非空前缀，缺省全部四阶段 |
| `modules` | 从依赖配方导入模块，项填写 `<设备>/<系统>[/<模块根>]`，或填写 `{<设备>/<系统>[/<模块根>]: [模块@代际...]}` 只导入列出的模块；配方全名须同时列入 `depends` |
| `depends` | 依赖配方列表；`@artifacts:<配方>@` 引用的配方自动烘烤，esp 表按它查找共享表 |
| `profiles` | 构建档映射，每项含 `env` 与 `fragments`；缺省 `dev`，由 `gloves bake --profile` 选择 |

必填段包含 `hardware`、`inputs`、`slices`；`rootfs`、`stamp`、`serve`、`taste`、`vendor`、`ramdisk`、`esp`、`depends` 按需出现。声明 `slices` 时须包含 `bake` 与 `pack`。配方目录按用途存放 `patches/`、`dts/`、`fragments/`、`include/`、`lists/`、`boot/`、`selinux/` 与 `service/` 等材料；跨配方引用填写 `../<系统>/<目录>/...`。

## 模块目录

模块根下的 `<id>/module.yaml` 声明单元的源码、构建与 `vendor` 伴随材料。目录布局包含 `module.yaml`、`src/`、可选的 `files/`、`selinux/` 与 `vendor.list`。模块根分工：

| 模块根 | 用途 |
|:--|:--|
| `modules/` | 自编树外内核模块 |
| `ACK/`、`Linux/` | 共享内核模块基座，按内核系列分开 |
| `hal/` | 通用硬件接口基座 |
| `service/` | 系统侧应用与覆盖包 |

内核模块根与 `hal/`、`service/` 之间禁止混用，`modules/` 单独出现。`module.yaml` 同时成为 `inputs.ingredient` 中名为 `<id>` 的角色，其 `vendor` 条目并入配方 `vendor` 段。

`module.yaml` 字段：

| 字段 | 含义 |
|:--|:--|
| `schema` | 格式版本，当前版本 `1` |
| `name` | 模块标识，须与目录名一致 |
| `version` | 模块版本，字符串，同时作为原料版本 |
| `kind` | 单元类别：`hal`、`app`、`overlay`、`kernel`、`files` |
| `description` | 一句话说明 |
| `depends` | 依赖的模块标识列表 |
| `load_order` | 加载顺序整数，缺省 `0`，较小值优先 |
| `interfaces` | 接口约束列表，每项 `{kind, name, version}`，`kind` 取值包括 `aidl`、`hidl`、`kmi` |
| `firmware` | 固件位置列表 |
| `source`、`path`、`prebuilt`、`build` | 与 `inputs.ingredient` 同名字段，`path` 相对模块目录 |
| `generations` | 代际列表，每项使用 SDK 版本字符串；声明后导出 `<id>@<代际>` |
| `vendor` | 伴随材料，见下 |

声明 `generations` 后，`src/`、`files/`、`selinux/` 与 `vendor.list` 由各代际共享；代际差异放在 `gen/<代际>/`，字段按映射递归合并，同名文件优先取自该目录。`prebuilt` 中的 `{generation}` 替换成当前代际。系统配方在 `modules` 中列出启用的模块；省略 `@` 时按 `hardware.sdk` 匹配代际。

`vendor` 字段：

| 字段 | 含义 |
|:--|:--|
| `lists` | 清单位置或 `{list, roots}` |
| `files` | 与 `vendor.files` 同形的 `{from, to, label}`，`from` 相对模块目录 |
| `links` | 与 `vendor.links` 同形的 `{to, target, label}` |
| `selinux` | `sepolicy` 与 `file_contexts` 相对位置；`file_contexts` 追加到 `etc/selinux/vendor_file_contexts` |

模块的 `vendor` 条目随 `module.yaml` 并入消费配方；`vendor.files` 条目可填 `append: true`，后续片段合并到同一目标。缺少 `vendor` 与 `slices` 的基座配方仅导出原料角色。

## hardware

| 字段 | 含义 |
|:--|:--|
| `soc` | 平台代号 |
| `sdk` | 系统 SDK 版本，用于代际模块匹配 |
| `kernel_flavor` | `mainline`、`gki` 或 `vendor` |
| `libc` | `glibc` 或 `bionic` |
| `bootloader` | 引导链标识 |
| `dtb` | 设备树源文件，相对配方目录 |
| `partitions` | `bootloader`、`rootfs`、`forbidden` 列表、`super` 容量；其余键声明分区容量，供 `avb` 段读取 |
| `features` | 硬件特性列表 |

## inputs

`inputs.ingredient` 声明原料，键名即角色；`inputs.material` 声明设备材料位置；`inputs.toolchain` 声明编译器；`inputs.placeholders` 与 `inputs.pantry` 声明每机占位值与二进制材料。

`inputs.toolchain` 字段：

| 字段 | 含义 |
|:--|:--|
| `cross` | 交叉编译器前缀，`build.env` 中的 `{cross}` 展开成该值 |
| `llvm` | AOSP 预编译包名或版本，同时把 `clang` 计入宿主依赖 |
| `rust` | rustup toolchain 名，同时把 `rustc` 与 `cargo` 计入宿主依赖 |
| `ndk` | Android 目标编译时置真，把 `cargo-ndk` 计入宿主依赖；NDK 位置由 `ANDROID_NDK_HOME` 给出 |

`inputs.material` 字段：

| 字段 | 含义 |
|:--|:--|
| `images` | 分区镜像目录，缺省 `pantry/<设备>/images` |
| `files` | 普通文件与厂商库目录，缺省 `pantry/<设备>/` |
| `edl` | EDL 备份目录，缺省 `pantry/<设备>/edl` |
| `ota` | OTA 包目录，缺省 `pantry/<设备>/ota` |
| `host` | 主机固件目录，缺省 `/usr/lib/firmware` |
| `upstream` | 上游下载基地址，缺省采用 linux-firmware 上游；缓存位于 `pantry/<设备>/.cache/upstream/` |

材料缺失时在终端询问位置；非终端运行使用 `--material <键>=<位置>` 预置。

### 原料

原料字段：

| 字段 | 含义 |
|:--|:--|
| `version` | 版本字符串，决定 `ingredient/<种类>/<版本>/` |
| `source` | `git`、`tarball`、`local` 或 `prebuilt` |
| `url`、`ref`、`sha256`、`hash` | 来源定位与校验；`tarball` 使用 `sha256` 或 `hash: <算法>:<值>` |
| `path` | `local` 来源的仓库内位置 |
| `patches` | 补丁文件、通配符或目录，按声明顺序应用 |
| `submodules` | `git` 子模组递归检出开关 |
| `prebuilt` | 预制产物来源，与 `build` 并存时由 `--hal` 选择 |
| `release`、`commit` | `prebuilt` 的追溯标识 |
| `artifacts` | 预制下载清单 `{文件名: sha256}`，配合 `url` 使用 |
| `build` | 构建声明，见下 |

`build` 字段：

| 字段 | 含义 |
|:--|:--|
| `env` | 追加环境变量，支持 `{cross}` 与 `{jobs}` |
| `files` | 铺进源码树的文件，每项 `{from, to}`；`from` 先按配方目录、再按 `pantry/<设备>/` 解析 |
| `defconfig` | 先执行的配置目标 |
| `fragments` | Kconfig 片段，在 `defconfig` 后合并 |
| `targets` | 随后执行的目标 |
| `modules` | `{list: <清单>}`：按依赖闭包平铺到 `lib/modules/<版本>` |
| `kmi` | GKI 符号表列表，构建后核对导出符号 |
| `requires` | 参与单元指纹的其它原料角色列表 |
| `cache` | 使用共享编译缓存，缺省关闭 |
| `outputs` | 收集的产物，每项 `{from, to, gzip}`；`to` 省略时沿用来源名 |
| `install` | 装入 rootfs 的规则：`modules` 取值为真时执行 `modules_install`；`tree` 每项给出 `{from, to}` |
| `make` | 替代构建命令，缺省 `make` |
| `script` | 构建脚本，按配方目录、仓库根顺序解析 |
| `signing_key` | 内核模块签名密钥，格式 `pantry:<相对位置>` |
| `args` | 传给 `build.script` 的参数列表 |
| `soong` | AOSP 树内编译声明，见 [oven.md](oven.md) |
| `apk` | 框架配置覆盖包声明：`to`、`files`、`android_jar`、`key`、`cert` |
| `dkms` | 树外模块声明，见下 |
| `kbuild` | Android 树外模块声明，见下 |

`profiles` 每项包含 `env` 与 `fragments`：`env` 覆盖构建者与主机等构建环境，`fragments` 列出该档合并的 Kconfig 片段。`gloves bake --profile <名称>` 选择档位，缺省 `dev`；配方未声明 `profiles` 时只接受 `dev`。

`build.soong`、`build.apk`、`build.script`、`build.dkms` 与 `build.kbuild` 互斥，每个单元选择一种。`build.script` 使用配方给出的脚本完成构建，与 make 系字段互斥；脚本位置按配方目录、仓库根顺序解析。

`dkms` 字段：

| 字段 | 含义 |
|:--|:--|
| `kernel` | 提供模块头与驱动源码的内核原料角色 |
| `patches` | 叠在源码上的板级补丁，相对配方目录，接受通配符 |

DKMS 包目录包含 `dkms.conf`、`Makefile` 与可选的 `sources` 清单。

`kbuild` 字段：

| 字段 | 含义 |
|:--|:--|
| `kernel` | 提供内核构建树的内核原料角色 |
| `modules` | 期望产出的 `.ko` 名列表，省略时收集全部 `.ko` |
| `extra` | 其它 kbuild 角色的符号表来源列表 |

kbuild 模块目录包含 kbuild `Makefile` 与源码，产物汇总到 `vendor_dlkm` 切片使用的 `dlkm/modules` 目录。

内核补丁目录的 `series` 在每行行尾使用 `# kind:` 标注层次，取值为 `dt`、`new-driver`、`driver-patch`、`core`、`diag`，多重性质使用 `+` 连接。`just kinds` 统计层次，`just kinds --profile release` 在诊断补丁存在时终止。

### pantry

`inputs.pantry` 列出由 `gloves fetch` 抽取的二进制材料，条目按声明顺序处理。pantry 按类别分层：手工来源位于 `raw/`，派生材料位于 `firmware/`、`gsi/`、`hal/`、`selinux/`、`config/`、`ramdisk/`、`packages/`、`emulator/` 与 `kernel-module/`，系统私有材料位于对应类别下的 `<系统>/` 子目录。

| 字段 | 含义 |
|:--|:--|
| `id` | 条目名，缺省输出到 `pantry/<设备>/<id>` |
| `from` | 材料来源，格式 `<前缀>:<参数>` |
| `steps` | 抽取步骤列表；目录来源禁止附带步骤 |
| `target` | 输出位置，相对 `pantry/<设备>/`；末尾斜线表示目录合并；缺省使用 `id` |
| `hash` | 单文件校验值，格式 `<算法>:<值>` |
| `tree` | 目录校验值，格式 `sha256:<值>` |

`from` 前缀：

| 前缀 | 含义 |
|:--|:--|
| `file:` | 本地文件，可接 `steps` |
| `dir:` | 本地目录，整棵作为产物 |
| `archive:` | tar 或 zip 归档，配合 `extract` 提取成员 |
| `partition:` | 分区镜像，来自 `inputs.material.images` |
| `edl:` | EDL 备份目录，来自 `inputs.material.edl` |
| `ota:` | OTA 包或 `payload.bin`，来自 `inputs.material.ota` |
| `host:` | 主机固件目录，来自 `inputs.material.host` |
| `upstream:` | 上游文件，经 `inputs.material.upstream` 下载并缓存 |

`file:<id>` 与 `dir:<id>` 可引用前面已声明条目的产物，须排在产出者之后。

`steps` 的每项包含 `op` 与参数，前一步产物作为下一步输入：

| `op` | 适用材料 | 参数 |
|:--|:--|:--|
| `extract` | 归档、ramdisk、OTA、镜像 | 归档与 ramdisk 用 `member`，OTA 用 `partition`，镜像用 `path` |
| `elf` | ELF 文件 | `symbol` |
| `carve` | 普通文件 | `magic`（可选）、`offset`、`length` |
| `raw` | 任意文件 | `offset`、`length` |
| `inflate` | 压缩文件 | 无参数 |
| `bootimg` | Android boot 镜像 | `member` 可选 |
| `command` | 任意文件 | `run`、`args`；占位符 `{in}`、`{out}`、`{aux:<材料 id>}` |

### 占位值

同型号设备之间相异的量在源码树中写成占位值，`inputs.placeholders` 声明键、占位值与落点：

```yaml
inputs:
  placeholders:
    - key: bd-address
      prompt: 蓝牙控制器地址，oeminfo 的 MAC 记录，小端字节序
      placeholder: 01 00 00 00 00 02
      files:
        - arch/arm64/boot/dts/qcom/sm8250-huawei-dby-w09.dts
```

| 字段 | 含义 |
|:--|:--|
| `key` | 键名，与 `--answer <键>=<值>` 同名 |
| `placeholder` | 源码树中的占位值原文，替换时按原字节匹配 |
| `files` | 落点文件，相对源码树根 |
| `prompt` | 交互式询问提示语，缺省使用 `key` |

开烤前解析：`--answer` 给出时直接使用，交互式终端询问，其余情况在编译前终止；取值与占位值相同时终止。替换仅作用于 `files` 声明的文件，落点文件缺失即终止。

## slices

每项对应一片成品。`format` 取值包括 `fit`、`ext4`、`f2fs`、`vfat`、`image`、`android-boot`、`edk2`、`vendor_boot`、`dtbo`、`vbmeta`、`super`，或填写 `@<键>` 从 `rootfs.options` 的同名 `choice` 交互项读取。

通用字段：

| 字段 | 含义 |
|:--|:--|
| `name` | 切片名，同时作为 loaf 内的目录名 |
| `format` | 切片格式 |
| `slots` | 取值 `ab` 时展开得到 `<name>_a`、`<name>_b` |
| `source` | 内容来源；`ext4`、`f2fs`、`vfat`、`image` 需要此项 |
| `size` | 镜像尺寸；文件系统缺省 `512M`；`auto` 由内容推算；与 `margin` 互斥 |
| `margin` | 相对来源尺寸的余量，`10%` 或 `128M`，仅 `super` 切片与成员使用 |
| `label` | 文件系统卷标，上限 16 字节 |
| `files` | `vfat` 逐条补入，每项 `{from, to}` |
| `avb` | 附加 AVB footer |
| `erase_footer` | 去掉来源镜像尾部的 AVB footer，仅 `image` 切片与 `super` 成员使用 |

`avb` 字段：

| 字段 | 含义 |
|:--|:--|
| `partition` | 分区名，缺省采用切片名去掉槽位后缀 |
| `size` | 分区容量，缺省采用 `hardware.partitions` 同名项 |
| `algorithm` | 签名算法，缺省采用 `stamp.algorithm`，均缺失时使用 `NONE` |
| `key` | 签名密钥，缺省采用 `stamp` 段密钥 |
| `rollback_index` | 回滚号 |

`avb` 适用于 `image`、`android-boot`、`vendor_boot`、`dtbo`、`ext4`、`f2fs`。

`source` 引用：`@rootfs` 指根文件系统；`@ramdisk@` 或 `@ramdisk:lz4` 指合成归档；`@ingredient:<角色>[/<成员>]` 指原料目录；`@slice:<名>` 指已有切片；`@artifacts:<设备>/<系统>@` 指另一份配方的 mix 产物，须列入 `depends`。单文件来源的 `file:` 先按 `pantry/<设备>/`、再按仓库根查找；其余无前缀位置按配方目录解析。

位置标记可用于各段文本字段：`@artifacts@`、`@prepare@`、`@mix@`、`@vendor@`、`@recipe@`、`@device@`、`@system@`。

### android-boot

| 字段 | 含义 |
|:--|:--|
| `header_version` | 头部版本 |
| `kernel`、`ramdisk`、`second`、`dtb` | 各段来源；`kernel` 必填 |
| `cmdline`、`cmdline_files` | 内核命令行；同时给出时以 `cmdline_files` 为准 |
| `os_version`、`os_patch_level`、`pagesize` | 头部文本字段 |
| `base`、`kernel_offset`、`ramdisk_offset`、`second_offset`、`tags_offset`、`dtb_offset` | 头部地址，`dtb_offset` 用于头版本 2 及以上 |

段字段支持 `{from, gzip, level}` 映射；`gzip: true` 以固定时间戳压缩，`level` 缺省 9。

### vendor_boot

| 字段 | 含义 |
|:--|:--|
| `header_version` | 头部版本 |
| `dtb` | 设备树文件或列表 |
| `ramdisk` | vendor ramdisk 归档 |
| `vendor_cmdline` | vendor 命令行 |
| `vendor_bootconfig` | bootconfig 文件或列表 |
| `os_version`、`os_patch_level`、`pagesize` | 头部文本字段 |

### dtbo

`dtb` 接受设备树列表；`page_size` 缺省 4096。

### vbmeta

| 字段 | 含义 |
|:--|:--|
| `chain` | 描述符来源，填写 `@slice:<名>` 列表 |
| `flags` | 头部 flags，整数 |
| `props` | 头部属性表 |
| `algorithm` | 签名算法，缺省采用 `stamp.algorithm` |
| `key` | 签名密钥，缺省采用 `stamp` 段密钥 |
| `rollback_index` | 回滚号 |

### super

| 字段 | 含义 |
|:--|:--|
| `partition` | 成员分区名，彼此相异 |
| `group` | 所属组，缺省 `main` |
| `source` | 成员来源 |
| `size` | 成员容量；省略时按来源尺寸与 `margin` 推算 |
| `margin` | 成员余量，`10%` 或 `128M`；缺省采用切片级 `margin` |
| `readonly` | 缺省 `true`；取值为 `false` 时设备侧 dm 设备允许写入，发布载荷前恢复缺省值 |
| `erase_footer` | 写入成员前去掉尾部 AVB footer |

成员容量上限来自 `hardware.partitions.super`，超出时终止。

### image

按 `source` 原样写入；声明 `erase_footer` 时先去掉尾部 AVB footer。

### fit

| 字段 | 含义 |
|:--|:--|
| `its` | 模板文件 |
| `data` | incbin 部件列表，每项 `{name, from, gzip, level}` |

`gzip: true` 时以 `mtime=0` 压缩，`level` 缺省 1。

### edk2

| 字段 | 含义 |
|:--|:--|
| `fd`、`bootshim`、`dtb` | 固件卷、BootShim 与设备树，均必填 |
| `header_version` | 只接受 `1` 与 `2`，缺省 `1` |
| `cmdline`、`os_version`、`os_patch_level`、`pagesize` | 头部文本字段；`pagesize` 缺省 2048 |

DBY-W09 的 `boot` 分区需要头版本 2；当前 `edk2`、`woa`、`skyward` 配方均声明 `header_version: 2`。该格式禁止声明 `avb`，payload 末尾按 4096 字节扇区补齐零字节。

### ext4 与 f2fs

以目录作为 `source`，`size` 缺省 `512M`。具有 SELinux 标签的 ext4 声明 `file_contexts`、可选的 `labels` 与 `mount`；`mount` 仅接受绝对位置，当前只支持 `/vendor`。包含 `file_contexts` 的 ext4 可使用 `size: auto`。

### vfat

以目录作为 `source`，或使用 `files` 逐条补入单个文件；两项至少声明一项。`size` 缺省 `512M`，可使用 `size: auto`，下限 64 MiB。

多套系统共用的 ESP 经 `serve` 的 `sync` 步骤写入，配方声明 `esp` 段；整片镜像写入仅用于分区尚无文件系统时的 `gloves serve --init-esp`。同时包含发行方文件与本次构建产物时，使用 `files` 逐条补入，`from` 可引用 `@slice:<名>`；重名时以 `files` 为准。

## ramdisk

`ramdisk` 段合成首阶段 ramdisk，产物位于 bake 目录的 `ramdisk.cpio<后缀>`，切片以 `@ramdisk@` 引用。

| 字段 | 含义 |
|:--|:--|
| `base` | 已有 ramdisk 归档，先展开再叠加其余项；声明它时可省略 `init` 与 `dirs` |
| `init` | 首阶段静态 init；省略 `base` 时必填 |
| `dirs` | 挂载点清单，每行一个相对位置；省略 `base` 时必填 |
| `files` | 逐项文件，`{from, to, mode}`，`mode` 缺省 0644 |
| `modules` | 模块来源：角色名，或 `{from, list}` 按清单求闭包 |
| `overlay` | 覆盖层目录或目录列表，按顺序合入 |
| `debug` | `{marker, prop}`：空标记文件与 `adb_debug.prop`；`marker` 缺省 `force_debuggable` |
| `compress` | 归档压缩形态：`gzip`、`lz4` 或 `none`，缺省 `gzip` |

`modules` 使用 `{from, list}` 时，按模块树的 `modules.dep` 收集清单闭包内的 `.ko`，并生成 `modules.load` 与 `modules.load.recovery`。

## esp 与 depends

`depends` 承担两项职责：`@artifacts:<配方>@` 引用的配方自动烘烤；`esp` 表按 `depends` 查找共享表文本。共享表位于引导固件一侧的 `esp.yaml`，解析顺序：`esp.table`、`depends` 中包含 `esp.yaml` 的配方、本配方目录的 `esp.yaml`。仅用于查找表的依赖排除在自动烘烤流程之外。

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
| `schema` | 表格式版本，当前版本 `1` |
| `partition` | GPT 分区名，serve 据此求偏移与 LUN |
| `volume` | 卷标，读回设备内容时核对 |
| `capacity` | 分区容量，须与设备分区长度一致并满足 4096 的整数倍 |
| `default_mode` | 条目缺省写入方式：`replace`、`keep` 或 `merge`，缺省 `replace` |
| `owners` | 位置归属；`prefix` 以 `/` 结尾表示目录，否则为单文件；同一前缀只能登记一次 |

配方一侧：

| 字段 | 含义 |
|:--|:--|
| `esp.table` | 表的位置，按配方目录、仓库根解析；缺省按 `depends` 或本配方目录查找 |
| `esp.entries[].to` | 卷内绝对文件位置，须落在 `owners` 登记的范围内且归本系统 |
| `esp.entries[].from` | 来源：`@slice:<名>`、`pantry:<对象>` 或配方相对位置 |
| `esp.entries[].mode` | `replace` 每次覆盖；`keep` 仅在设备缺少文件时写入；`merge` 按 SimpleInit 配置合并 |

`merge` 保留设备侧已有取值、注释与新增块，仅追加仓库文件中设备缺少的键；解析失败或标量与块冲突时终止并提示 `--replace`。SimpleInit 的 `simpleinit.uefi.cfg` 使用 `merge`。归属冲突、容量相异或引用未声明切片在写入前终止。

## vendor

`vendor` 段把来源铺成一棵 `/vendor` 树，并生成 `file_contexts` 与 `labels`；产出位于 `mix/vendor/`，切片用 `@vendor@/tree`、`@vendor@/file_contexts`、`@vendor@/labels` 引用。

| 字段 | 含义 |
|:--|:--|
| `mount` | 仅支持 `/vendor` |
| `roots` | 名称与目录的映射；来源可使用 `pantry:<相对位置>`、`ingredient:<角色>`、`material:<键>`、`@artifacts/<角色>`、`@mix`、`@prepare` 或配方相对位置 |
| `lists` | 每项 `{list, roots}`；清单每行三列（位置、标签、可选来源根） |
| `files` | 每项 `{from, to, label}`；`append: true` 追加到同名目标 |
| `trees` | 每项 `{from, to, label, list}`；按 `list` 提取其中几项，`from` 可使用多个根 |
| `globs` | 每项 `{from, pattern, to, label}` |
| `links` | 每项 `{to, target, label}` |

`roots` 的 `pantry:` 指向 `pantry/<设备>/`；`@artifacts/<角色>` 指本轮产物根或 `prebuilt` 目录；`@artifacts:<配方>@/<角色>` 指依赖配方产物根；无前缀位置先按配方目录、再按 pantry 解析。

## rootfs

| 字段 | 含义 |
|:--|:--|
| `base` | 基础原料角色名，使用其 `prepare` 产物 |
| `packages` | 要安装的包 |
| `files` | 覆盖目录，相对配方目录 |
| `enable` | 要启用的 systemd 单元 |
| `mask` | 要屏蔽的 systemd 单元 |
| `mirrors` | pacman 镜像列表，缺省采用清华 Arch Linux ARM 镜像 |
| `repos` | 启用的仓库，缺省 `core`、`extra` |
| `options` | 交互项列表，见下 |

`options` 字段：

| 字段 | 含义 |
|:--|:--|
| `key` | 键名，与 `--answer <键>=<值>` 同名 |
| `type` | `choice`、`text`、`confirm` 或 `password` |
| `prompt` | 交互提问语 |
| `choices` | `choice` 类型的候选列表 |
| `default` | 缺省取值；`choice` 的缺省值须在 `choices` 内 |
| `packages` | `choice` 候选对应的额外包列表 |
| `when` | 指定前序答案成立时启用；填写单个键名或键名列表 |
| `account` | `password` 类型的目标账号，缺省使用 `key`；`user` 表示新建普通用户 |

`password` 项仅保留在内存，由终端输入或 `--passwords` 提供的 `账号:crypt哈希` 文件给出；其余答案写入 `mix/answers.json`。`create_user`、`user_name` 与 `sudo` 属于新建用户的交互项。Linux 配方同时安装 `linux-aarch64` 与 `linux-aarch64-headers`，树外包在两者版本串一致时装入。

## 内核模块签名

内核配方通过 `build.signing_key` 声明模块签名密钥，例如 `pantry:keys/cowave-fall/kernel-signing.pem`。密钥与同名 `.x509` 证书位于 `pantry/<设备>/keys/`；目录权限 `0700`，私钥权限 `0600`，权限过宽时终止。密钥正文仅保存在密钥文件中，配方、日志、crumb 与 loaf 记录均无密钥正文。

## stamp

```yaml
stamp:
  key_id: avb
  algorithm: SHA256_RSA2048
```

| 字段 | 含义 |
|:--|:--|
| `key_id` | 密钥名，缺省 `avb` |
| `algorithm` | 签名算法，拒绝 `NONE` |

密钥位于 `pantry/<设备>/keys/avb.pem`；多套使用 `avb-<名字>.pem`。同目录可放配套的 `avb_pkmd.bin` 或 `avb-<名字>_pkmd.bin` 作为 public key metadata。私钥权限须在 `0600` 以内。

## serve

`serve` 段按通道分节，每节包含有序步骤；`gloves serve` 一次只执行一节。顶层 `loader` 指定 EDL Firehose programmer，依次在 `pantry/<设备>/`、`inputs.material.images` 与仓库根查找；分节之外的键只允许 `loader`。

```yaml
serve:
  loader: Huawei865870_devprg.elf
  edl:
    - {flash: super, partition: super:metadata}
    - {flash: vendor, partition: super:vendor}
    - {reboot: system}
  fastboot:
    - {boot: fit, addr: 0xa6000000, staging: staging, staging_size: 255M,
       cmdline: cmdline, bootconfig: [bootconfig],
       env_part: reserved1, env_size: 0x1f000}
```

每步声明一项动作。`fastboot` 支持 `flash`、`erase`、`set_active`、`reboot` 与 `boot`；`edl` 支持 `flash`、`erase`、`sync` 与 `reboot`。

| 动作 | 字段与限制 |
|:--|:--|
| `flash` | `flash: <切片名或固件文件>`、`partition: <物理分区>`；`partition` 取值 `super:<逻辑分区>` 或 `super:metadata` 时仅适用于 `edl`；`disable_verification` 仅适用于 `fastboot` |
| `erase` | `erase: <物理分区>`；`erase: misc` 用于复位前抹掉 BCB |
| `set_active` | `set_active: a` 或 `b` |
| `reboot` | `fastboot` 接受 `system`、`bootloader`、`recovery`、`fastbootd`；`edl` 只接受 `system` |
| `sync` | `sync: <表里的分区名>`，仅适用于 `edl`；执行 ESP 差异写入 |
| `boot` | `boot: <切片名或固件文件>`、`addr`、`staging`（必填）、`staging_size`、`cmdline`、`bootconfig`（至少一项）、`env_part` 与 `env_size`（成对出现）、`block_size`（缺省 4096）、`chunk_blocks`（缺省 8192） |

`flash` 与 `boot` 的来源先查本次 loaf 的切片名，再按配方目录、`pantry/<设备>/` 查找固件文件；同名时以本次产物为准。`sync` 写入本配方条目与共享表显式登记的条目；`--init-esp` 重建 FAT32，`--replace` 覆盖 `keep`、`merge` 条目。`super:<逻辑分区>` 与 `super:metadata` 执行局部写入，成员布局与设备相异时终止并提示整片写入。

`boot` 步骤启动 FIT 镜像；命令行来自 `cmdline` 与 `bootconfig` 列出的文件。声明 `env_part` 与 `env_size` 时同时写入只含 `bootargs` 的环境镜像，供复位后的自启动使用。

## taste

| 字段 | 含义 |
|:--|:--|
| `transport` | `adb` 或 `ssh-usb-ecm` |
| `host` | `ssh-usb-ecm` 主机地址，缺省 `10.0.0.2` |
| `user` | `ssh-usb-ecm` 账号，缺省 `root` |
| `checks` | 非空检查项列表，`name` 彼此相异 |

检查项字段：

| 字段 | 含义 |
|:--|:--|
| `name` | 检查项名，与 `--check <名>` 同名 |
| `run` | 设备上执行的命令，非空字符串 |
| `timeout` | 单项超时秒数，正整数，缺省 30 |
| `expect` | 去除首尾空白后的完整输出与给定值相等 |
| `expect_contains` | 输出中出现给定子串 |
| `expect_nonempty` | 取值为 `true`，检查输出去除空白后非空 |

三项期望恰好声明一项。命令非零退出或超时记为失败，其余检查继续执行。
