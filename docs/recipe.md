# 配方

一份配方对应「一台设备上的一个系统」，文件位于 `recipe/<设备>/<系统>/recipe.yaml`，全名写作
`<设备>/<系统>`。同一设备可以并存多份系统配方，设备代号单独保留，pantry 等设备级材料据此
定位。

顶层字段：

| 字段 | 含义 |
|:--|:--|
| `schema` | 格式版本，当前为 `1` |
| `device` | 设备代号，须为单一路径分量 |
| `system` | 系统名，须为单一路径分量 |
| `description` | 一句话说明 |

其余九段：`hardware`、`inputs`、`slices` 必填，`rootfs`、`stamp`、`serve`、`taste`、`vendor`、
`ramdisk`、`esp` 按需出现；`depends` 同样按需，见 [esp 与 depends](#esp-与-depends)。共享材料
放在某个系统配方目录下的 `shared/`，例如 `recipe/<设备>/aosp16/shared/`。每个配方显式写出
共享目录的路径（同目录内写 `shared/...`，跨配方写 `../aosp16/shared/...`），解析规则不为
共享材料另立字段。

## hardware

| 字段 | 含义 |
|:--|:--|
| `soc` | 平台代号 |
| `kernel_flavor` | `mainline`、`gki` 或 `vendor` |
| `libc` | `glibc` 或 `bionic` |
| `bootloader` | 引导链标识 |
| `dtb` | 设备树源文件，相对配方目录 |
| `partitions` | 烧写目标与约束：`bootloader`、`rootfs`、`forbidden` 列表、`super` 容量；其余键写分区容量（如 `recovery: 128M`），供 `avb` 段按分区名取尺寸 |
| `features` | 硬件特性列表 |

## inputs

`inputs.ingredient` 声明要哪些原料，键名即角色；`inputs.material` 声明设备材料所在的目录；
`inputs.toolchain` 声明编译器，字段为 `cross`（交叉编译器前缀）、`llvm`（AOSP 预编译包的
版本）、`rust`（rustup 里的 toolchain 名，同时把 `cargo` 计入宿主依赖）与 `ndk`（为 Android
目标编译时置真，把 `cargo-ndk` 计入宿主依赖；NDK 本身由 `ANDROID_NDK_HOME` 给出）。

每条原料的字段：

| 字段 | 含义 |
|:--|:--|
| `version` | 版本字符串，决定 `ingredient/<种类>/<版本>/` |
| `source` | `git`、`tarball`、`local` 或 `prebuilt` |
| `url`、`ref`、`sha256` | 对应来源的定位与校验 |
| `path` | `local` 来源的仓库内路径，`prepare` 直接读取，不再复制到 `ingredient/` |
| `patches` | 补丁文件、通配符或目录，按声明顺序应用 |
| `submodules` | `git` 来源的子模组，为真时递归检出，见 [cli.md](cli.md#fetch) |
| `prebuilt` | 预制产物来源，与 `build` 并存时由 `--hal` 选择 |
| `build` | 编译方式，见下 |

`build` 段字段：

| 字段 | 含义 |
|:--|:--|
| `env` | 追加的环境变量，支持 `{cross}` 与 `{jobs}` |
| `files` | 编译前铺进源码树的文件，`from` 先按配方目录、再按 `pantry/<设备>/` 解析 |
| `defconfig` | 先执行的配置目标 |
| `fragments` | Kconfig 片段，在 `defconfig` 之后合并，随后 `olddefconfig` |
| `targets` | 随后执行的目标 |
| `modules` | `{list: <清单>}`：按 `modules.dep` 求依赖闭包，平铺成 `lib/modules/<版本>` |
| `kmi` | GKI 符号表，构建后核对导出面 |
| `cache` | `true` 时这一单元的编译走共享 ccache（`cache/`），默认关 |
| `outputs` | 从源码树解出的产物，`{from, to, gzip}` |
| `install` | 装进 rootfs 的内容：`modules` 与 `tree`；`tree` 的每项给出 `{from, to}`，来源是目录时整棵铺开，是文件时按 `to` 落位：末字是斜线时铺进该目录并保留原名，否则整条当作落点路径 |
| `make` | 替代的构建命令 |
| `script` | 构建脚本，按配方目录、仓库根的顺序解析；与 `soong`、`apk` 及 make 系字段互斥 |
| `args` | 传给 `build.script` 的参数列表 |
| `soong` | 改由 AOSP 树的 soong 编，见 [oven.md](oven.md) |
| `dkms` | 树外模块：`{kernel: <原料角色>, patches: [<路径>]}`，见下 |

`build.script` 把整套构建交给脚本：`mix` 铺好源码树之后执行 `bash <脚本> <args...>`，脚本自己
完成配置、编译与安装，`outputs` 照常收集产物。脚本内容计入单元与阶段指纹，改一行脚本即重做
mix。脚本是普通的 shell 程序，调用方的环境在它里面继续可见（`cargo`、`rustup` 与 NDK 靠
`HOME`、`CARGO_HOME`、`ANDROID_NDK_HOME` 找自己的东西），配方 `env` 里定下的值与 `mix`
注入的可复现变量仍然盖过调用方那一份。EDK2 固件使用这条途径，脚本为
`tools/host/qcom/edk2-build.sh`；Skyward 的脚本为 `recipe/dby-w09/skyward/build.sh`。

`build.dkms` 交叉编译树外模块：发行方内核不自行编译，板级差异落在七个树外包与一棵设备树。
包目录（`source: local` 的 `path`）只放三样东西：`dkms.conf`（包名、版本与模块清单）、`Makefile`
（`obj-m` 入口）、`sources`（取源清单，每行「内核源码路径 包内落点」两列）。驱动源码在每轮
构建时从 `kernel` 指向的内核原料里取出，`patches` 里的板级补丁叠在这份副本上，补丁仍是驱动
改动的唯一来源。

编译对内核原料的构建树进行：那棵树先由配方里的 `modules_prepare` 目标准备，`.config`、
`Module.symvers` 与 `localversion` 文件来自发行版头文件包，模块头的版本串与导出符号因此与设备
上运行的内核一致。产物分两处：`.ko` 装进 `/usr/lib/modules/<版本>/updates/dkms/`，清掉编译中间
物的包源码装进 `/usr/src/<包名>-<版本>/`。设备侧安装 `dkms` 与内核头之后，首次启动把源码树
登记进 DKMS 的库，内核包升版那一轮的 dkms 钩子会为每个新内核重编一遍。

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
| `patches` | 叠在取来源码上的板级补丁，路径相对配方目录；内容计入单元指纹 |

取源清单 `sources` 每行两列：第一列是内核源码树里的路径，第二列是它在包内的落点。两列都写
源码树路径时补丁原样应用；单文件与整棵目录按同一份清单处理。

内核补丁目录里的 `series` 是清单：每行一个补丁文件名，行尾用 `# kind:` 标注这条补丁与内核源码的
耦合层次，取值为 `dt`、`new-driver`、`driver-patch`、`core`、`diag`，多重性质用 `+` 连接。
`just kinds` 按层次计数，`just kinds --profile release` 在诊断补丁仍然留在目录里时终止。判定依据
与各层次的含义见 `tools/host/patch-kinds.py` 的说明。

`inputs.material` 的 `images`、`files`、`edl`、`ota`、`host`、`upstream` 给出各类材料的目录，
`pantry` 列表声明要抽出的条目。

pantry 的材料按 `pantry/<设备>/<id>` 存放，而 pantry 是设备级的：同一台设备的多套系统配方
共用一份。同一个 `id` 在两份配方里指代相异内容时，后执行 `gloves fetch` 的一方会覆盖产物与步骤
记录，另一方之后的 `gloves bake` 会在指纹核对处终止。含义相异的材料要各取一个 `id`，产物进
镜像时的文件名由 `target` 或构建段的 `to` 另行决定。

## placeholders

同型号设备之间不一致的量（蓝牙地址、触摸校准、面板批次参数）在源码树里写成占位值，
`inputs.placeholders` 声明它们的键、占位值与落点：

```yaml
inputs:
  placeholders:
    - key: bd-address
      prompt: 蓝牙控制器地址（oeminfo 的 MAC 记录，小端字节序）
      placeholder: "[01 00 00 00 00 02]"
      files:
        - arch/arm64/boot/dts/qcom/sm8250-huawei-dby-w09.dts
```

| 字段 | 含义 |
|:--|:--|
| `key` | 键名，与 `--answer <键>=<值>` 同名 |
| `placeholder` | 源码树里的占位值原文，替换时按字节匹配 |
| `files` | 落点文件，相对源码树根 |
| `prompt` | 交互式询问时的提示语 |

开烤前一次解析：`--answer` 给出时直接使用，交互式终端上提示后询问，其余情况在编译之前
终止；数值与占位值相同时亦终止。替换只作用于 `files` 声明的文件，落点文件缺失即终止；数值
计入 mix 的输入指纹与 crumb，换一个地址便会重新生成镜像。

## slices

每项是一片成品：

| 字段 | 含义 |
|:--|:--|
| `name` | 切片名，也是 loaf 内的目录名；声明 `slots` 时展开为 `<name>_a`、`<name>_b` |
| `format` | `fit`、`ext4`、`f2fs`、`vfat`、`image`、`android-boot`、`edk2`、`vendor_boot`、`dtbo`、`vbmeta`、`super`，或 `@<键>` 读交互结果 |
| `source` | 内容来源，见下 |
| `size` | 镜像尺寸，如 `16M`、`8G`，或 `auto` 按内容推算 |
| `margin` | 相对来源镜像尺寸的余量，`10%` 或 `128M` |
| `label` | 文件系统卷标 |
| `files` | `vfat` 的逐条补入：`from` 写 `@slice:<名>`、材料引用或配方目录内的相对路径，`to` 写镜像内的相对路径 |
| `avb` | `{partition, size, algorithm, key, rollback_index}`，为 payload 附加 AVB footer |
| `chain` | `vbmeta` 收录哪些切片的描述符 |
| `file_contexts`、`labels`、`mount` | 带 SELinux 标签的 ext4 |
| `its`、`data` | `fit` 的模板与 incbin 部件 |
| `kernel`、`ramdisk`、`dtb`、`cmdline`、`cmdline_files`、`os_version`、`os_patch_level`、`pagesize`、`header_version` | 引导类切片（`android-boot` 与 `vendor_boot`） |
| `base`、`kernel_offset`、`ramdisk_offset`、`second_offset`、`tags_offset`、`dtb_offset` | `android-boot` 的头部地址，逐项交给 mkbootimg 的同名选项，写法与 `0x8000` 一致；`dtb_offset` 只用于头版本 2 及以上 |
| `fd`、`bootshim`、`dtb`、`cmdline`、`pagesize`、`header_version` | `edk2` 切片：固件卷、跳板、设备树、命令行与设备树的摆法（`1` 接在 gzip 流之后，`2` 进独立 dtb 段，缺省 1） |
| `members` | `super` 的子分区表 |

`edk2` 切片拼一份头版本 1 的 boot image：`bootshim` 接 `fd` 经 mtime 归零的 gzip 压缩，`dtb` 的
字节接在 gzip 流之后，ramdisk 段留一个空行文件。头部地址取 mkbootimg 的缺省基址、三个偏移
全 0，页大小缺省 2048，头版本固定为 1；这套写法与 `edk2-msm` 自带的打包脚本一致，也是 ABL
唯一接受的形态（头版本 2 加独立 dtb 段的镜像在 DBY-W09 上不会被加载）。该格式没有 AVB footer
的位置，`avb` 段对它报错。

`super` 成员每项给出 `partition`、`group`、`source`，可选 `size`、`margin`、`readonly`。
`readonly` 缺省为 `true`；开发期写 `false` 时设备上的 dm 设备可写，配合手动 remount 推送
文件，发布载荷前恢复缺省值。

`android-boot` 切片交给 `mkbootimg`：`kernel`、`ramdisk`、`second`、`dtb` 各占一段，`cmdline`
与 `cmdline_files` 二选一写进头部，`header_version` 决定头部形态。段可以写成
`{from, gzip, level}` 映射：`gzip: true` 时先在阶段目录里以固定时间戳压缩再写进头部，级别
缺省 9。ABL 解压内核段，原厂 recovery 链的内核就是一份 gzip 流，因此换内核时照这个形态写。
头部地址缺省跟随 mkbootimg 的缺省基址；厂商镜像把 `base` 写成 0、各段写成绝对偏移时，按
原值写进配方就能得到同一组地址。

`source` 的显式引用有五种：`@rootfs` 指 mix 组装的根文件系统，`@ramdisk@`（可写
`@ramdisk:lz4`）指 bake 合成的归档，`@ingredient:<角色>[/<成员>]` 指原料目录，
`@slice:<名>` 指前面已产出的 payload，`@artifacts:<设备>/<系统>@` 指另一份配方 mix 阶段的
产物目录。最后一种让一份载荷复用另一份配方编出来的内核一类产物，被引用的配方须写进
`depends`，归属只在一处声明；产物缺失时报出对方该先执行哪一段。材料前缀 `file:`、`archive:`、
`partition:`、`ota:`、`edl:`、`host:` 按 pantry 的定位规则查找，其余写法按配方目录解析。

`vfat` 与 `ext4`、`f2fs` 一样以目录为来源，`source` 也可以写 `file:` 或 `dir:` 指向
pantry 里的整棵树。镜像用 `mkfs.vfat` 建、用 `mcopy` 灌入：卷 ID 与保留字段由
`--invariant` 定住，目录项时间取自源文件的 mtime，打包前先把来源树复制成一份 mtime 统一的
副本，同一份来源因此得到同一串字节。`size: auto` 按内容加 16 MiB 余量与簇尾浪费推算。
整片成型、且由一套配方独占的 FAT 卷用这个格式。

多套系统共用的 ESP 用 serve 的 `sync` 步骤写，配方里声明 `esp` 段，见
[esp 与 depends](#esp-与-depends)。整片镜像一次写完会盖掉别的系统放进去的文件，所以只在
分区还没有文件系统时用 `gloves serve --init-esp` 建立一次。

ESP 里既有发行方准备的文件、又有本仓库刚打包的引导镜像时，用 `files` 逐条补入，
`from` 可写 `@slice:<名>` 取本次构建的 payload。`source` 与 `files` 声明其中一项即可：
只有 `files` 时镜像里的顶层目录按 `to` 的层级建出。两条来源重名时以 `files` 为准，
声明顺序也是写入顺序。

路径标记在各段的文本字段里通用：`@artifacts@`、`@prepare@`、`@mix@`、`@vendor@`、`@recipe@`、
`@device@`、`@system@`。

## ramdisk

首阶段 ramdisk 由这一段合成，产物是 bake 目录下的 `ramdisk.cpio<后缀>`，切片以 `@ramdisk@`
引用：

| 字段 | 含义 |
|:--|:--|
| `base` | 既有 ramdisk 归档（gzip 或 lz4 的 cpio），先整份解开铺进根再叠其余各项；写了它时 `init` 与 `dirs` 可以省去 |
| `init` | 首阶段静态 init，按配方目录再按 `pantry/<设备>/` 解析 |
| `dirs` | 挂载点清单文件，每行一个相对路径 |
| `files` | 逐项文件，`{from, to, mode}`，`mode` 省略为 0644 |
| `modules` | 采用哪条原料的 `modules/` 产物（写角色名）；或写 `{from, list}` 从一处模块树按本配方的清单取闭包 |
| `overlay` | 覆盖层目录或目录列表，按顺序整体合入根 |
| `debug` | `{marker, prop}`：空标记文件与 `adb_debug.prop` 成对写入 |
| `compress` | ramdisk 归档的缺省压缩形态：`gzip`、`lz4`（legacy 帧）或 `none` |

`modules` 写映射时，`from` 指向一棵模块树（`lib/modules` 的上一层，或唯一的版本目录本身），
`list` 指向本配方的模块清单：依赖按那棵树的 `modules.dep` 补齐，只收闭包里的 `.ko`，索引
文件照搬，`modules.load` 与 `modules.load.recovery` 按闭包顺序重写。恢复模式的 init 按
`modules.load.recovery` 加载模块，名单之外的驱动因此不进镜像也不占内存。

底座归档的压缩形态按字节判定，解包交给 `cpio`，权限位按归档记录恢复：厂商首段 ramdisk 里的
`e2fsck` 这类可执行文件因此照旧可执行。整棵树的 mtime 归一到 `SOURCE_DATE_EPOCH`，cpio 用
`--reproducible` 收集，同一份输入得到同一串字节。

## esp 与 depends

一块 ESP 常常由多套系统共用：引导固件放启动配置，Android 放 `boot.img`，Windows 放
`/EFI/`。表的归属写在引导固件那一侧的配方目录（`esp.yaml`），其余配方只声明自己要写的
条目，引用那份表。表的路径解析顺序：先看 `esp.table`；其次看 `depends` 里哪个配方带
`esp.yaml`；最后看本配方目录下的 `esp.yaml`。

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
| `partition` | GPT 里的分区名，serve 按它求偏移与 LUN |
| `volume` | 卷标，读回设备内容时核对（FAT 的 11 字节上限） |
| `capacity` | 分区容量，须与设备上的分区长度一致且为 4096 的整数倍 |
| `default_mode` | 条目缺省的写入方式，`replace` 或 `keep` |
| `owners` | 位置归属：`prefix` 以 `/` 结尾表示整个目录，否则是单个文件；匹配取最长的一条，同一前缀只能登记一次 |

配方一侧：

```yaml
depends: [<设备>/edk2]
esp:
  entries:
    - {to: /aosp/boot.img, from: "@slice:android_boot"}
```

| 字段 | 含义 |
|:--|:--|
| `esp.table` | 表的落点，按配方目录再按仓库根解析；缺省时按 `depends` 或本配方目录找 |
| `esp.entries[].to` | 卷内的绝对路径，须落在 `owners` 登记的范围内，且归本系统 |
| `esp.entries[].from` | 来源：`@slice:<名>` 取本次 loaf 的切片，`pantry:<对象>` 取 pantry 里的文件，其余按配方目录解析 |
| `esp.entries[].mode` | `replace` 每次覆盖；`keep` 只在设备上缺这份文件时写入 |

`keep` 用于设备侧会自己改写的文件。`SimpleInit` 的运行时配置 `simpleinit.uefi.cfg` 就是
这种：菜单与默认项保存在 esp 上，每次下发都覆盖会抹掉设备侧的调整，重置时用
`gloves serve --replace`。

归属冲突在开写之前报出：两个系统登记同一个前缀、条目落在别人的前缀里、条目引用了未声明
的切片、表里的容量与设备分区长度不一致，四种情形都终止，设备上不会留下半写状态。

## rootfs

| 字段 | 含义 |
|:--|:--|
| `base` | 基础原料名，用其 prepare 产物 |
| `packages` | 要安装的包 |
| `files` | 覆盖目录，相对配方目录 |
| `enable` | 要启用的 systemd 单元 |
| `options` | 交互项：`key`、`type`、`prompt`、`choices`、`default`、`packages`、`when` |
| `accounts` | 账户与密码项 |

交互项有 `choice`、`text`、`confirm`、`password` 四种。非密码项的结果写进
`out/oven/<配方>/mix/answers.json`，参与阶段指纹；密码接受 `--passwords` 给出的
`账号:crypt哈希` 文件，或在终端交互读取。

Linux 侧运行仓库里的发行版内核，`packages` 里同时写 `linux-aarch64` 与
`linux-aarch64-headers`：前者提供设备上的内核与 initramfs，后者定下树外包的模块头。
`mix` 在铺树外包之前核对两边版本串，相异时终止并提示同步内核原料与头文件材料。

## stamp 与 serve

`stamp` 段：`{key_id, algorithm}`，密钥放在 `pantry/<设备>/keys/avb.pem`，多套写
`avb-<名字>.pem`。私钥权限须为 `0600`。

`serve` 段按通道分节，每节是一串有序步骤：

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

步骤动作有 `flash`（把切片写到物理分区、`super:<逻辑分区>` 或 `super:metadata`）、`erase`
（抹掉整个物理分区）、`set_active`、`reboot` 与 `boot`（经 U-Boot 引导 FIT）。`fastboot` 通道
支持全部动作，`edl` 通道支持 `flash`、`erase`、`sync` 与 `reboot`；`erase: misc` 用于复位前
抹掉 BCB。

`sync` 是 ESP 的差异写，参数写表里的分区名（例如 `{sync: esp}`）。它读回设备上的整块
FAT32，用 `mcopy` 把本配方的条目写进读回的副本，逐 4 KiB 比较之后只回写变更段，
每段写完即回读比对。写序为数据区 → FAT → 引导扇区：掉电时 FAT 不指向未写内容，最坏
结果是本系统的文件内容不完整，下一次 `sync` 按差异补齐；其它系统的文件不参与写入。
变更段超过 32 段或写入量超过分区的七成时改为整片写入，那一次的字节与逐段写相同。
读回的分区不是 FAT32、或卷标与表里的 `volume` 不一致时终止，并提示用
`gloves serve <loaf> --init-esp`。

`flash` 与 `boot` 的来源按名字先后在两处查找：先认本次 loaf 里的切片名，找不到时按配方目录、
次按 `pantry/<设备>/` 解析成固件件。这样原厂分区镜像（例如 ABL 做 AVB 校验的 `ramdisk`）
可以原样留在 pantry，不必先包成切片；同名时以本次烤出的产物为准。

`boot` 步骤经 U-Boot 的 fastboot 写入暂存分区再读回内存 `bootm`。内核命令行来自
`cmdline` 与 `bootconfig` 列出的文件，`bootm` 不读 FIT 配置里的 `bootargs`，这些内容只经
环境变量 `bootargs` 传下去。U-Boot 菜单的自启动路径（`bootcmd` → `bootmenu` →
`boot_android`）也从环境变量取命令行，而板上持久的那份只是环境分区里的镜像（`preboot`
用 `env import -c` 从它导入 `bootargs`）。声明 `env_part` 与 `env_size` 时，下发会在读回与
`bootm` 之间用 `mkenvimage` 生成只含 `bootargs` 一项的环境镜像并写进该分区，复位之后
的自启动与本次下发使用同一份参数；缺这两项时自启动沿用板上已有的环境变量。`env_size`
须与 U-Boot 的 `env_load_size` 一致，否则板上校验 CRC 不过而回落到默认环境。

`super:<逻辑分区>` 只覆盖该分区的 extent，写入前读出 `super` 开头的元数据并交给 `lpdump`
解算位置。`super:metadata` 只写开头的 132 KiB 元数据区，写入前比较设备与本地产物的成员
布局，布局一致才动笔，因此成员尺寸变化时终止并提示改为整片写 `super`；成员在 `slices`
里声明固定 `size` 时布局跨轮稳定，元数据局部写可以长期使用。

`taste` 段：`transport` 为 `adb` 或 `ssh-usb-ecm`，`checks` 为检查项列表，每项给出 `name`、
`run`、`timeout` 与一项期望（`expect`、`expect_contains`、`expect_nonempty`）。
