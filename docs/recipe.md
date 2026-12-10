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

其余九段：`hardware`、`inputs`、`slices` 必填，`rootfs`、`stamp`、`serve`、`taste`、
`vendor`、`ramdisk` 按需出现。同一设备的多个系统共用的材料置于 `recipe/<设备>/_shared/`，
配方以 `../_shared/...` 引用。

## hardware

| 字段 | 含义 |
|:--|:--|
| `soc` | 平台代号 |
| `kernel_flavor` | `mainline`、`gki` 或 `vendor` |
| `libc` | `glibc` 或 `bionic` |
| `bootloader` | 引导链标识 |
| `dtb` | 设备树源文件，相对配方目录 |
| `partitions` | 烧写目标与约束：`bootloader`、`rootfs`、`forbidden` 列表、`super` 容量 |
| `features` | 硬件特性列表 |

## inputs

`inputs.ingredient` 声明要哪些原料，键名即角色；`inputs.material` 声明设备材料所在的目录；
`inputs.toolchain` 声明编译器。

每条原料的字段：

| 字段 | 含义 |
|:--|:--|
| `version` | 版本字符串，决定 `ingredient/<种类>/<版本>/` |
| `source` | `git`、`tarball`、`local` 或 `prebuilt` |
| `url`、`ref`、`sha256` | 对应来源的定位与校验 |
| `path` | `local` 来源的仓库内路径 |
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
| `outputs` | 从源码树解出的产物，`{from, to, gzip}` |
| `install` | 装进 rootfs 的内容：`modules` 与 `tree` |
| `make` | 替代的构建命令 |
| `script` | 构建脚本，按配方目录、仓库根的顺序解析；与 `soong`、`apk` 及 make 系字段互斥 |
| `args` | 传给 `build.script` 的参数列表 |
| `soong` | 改由 AOSP 树的 soong 编，见 [oven.md](oven.md) |

`build.script` 把整套构建交给脚本：`mix` 铺好源码树之后执行 `bash <脚本> <args...>`，脚本自己
完成配置、编译与安装，`outputs` 照常收集产物。脚本内容计入单元与阶段指纹，改一行脚本即重做
mix。EDK2 固件使用这条途径，脚本为 `tools/host/qcom/edk2-build.sh`。

`inputs.material` 的 `images`、`files`、`edl`、`ota`、`host`、`upstream` 给出各类材料的目录，
`pantry` 列表声明要抽出的条目。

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
| `format` | `fit`、`ext4`、`f2fs`、`image`、`android-boot`、`edk2`、`vendor_boot`、`dtbo`、`vbmeta`、`super`，或 `@<键>` 读交互结果 |
| `source` | 内容来源，见下 |
| `size` | 镜像尺寸，如 `16M`、`8G`，或 `auto` 按内容推算 |
| `margin` | 相对来源镜像尺寸的余量，`10%` 或 `128M` |
| `label` | 文件系统卷标 |
| `avb` | `{partition, size, algorithm, key, rollback_index}`，为 payload 附加 AVB footer |
| `chain` | `vbmeta` 收录哪些切片的描述符 |
| `file_contexts`、`labels`、`mount` | 带 SELinux 标签的 ext4 |
| `its`、`data` | `fit` 的模板与 incbin 部件 |
| `kernel`、`ramdisk`、`dtb`、`cmdline_files`、`os_version`、`page_size` | 引导类切片 |
| `fd`、`bootshim`、`dtb`、`cmdline`、`pagesize` | `edk2` 切片：固件卷、跳板、设备树与命令行 |
| `members` | `super` 的子分区表 |

`edk2` 切片拼一份头版本 1 的 boot image：`bootshim` 接 `fd` 经 mtime 归零的 gzip 压缩，`dtb` 的
字节接在 gzip 流之后，ramdisk 段留一个空行文件。头部地址取 mkbootimg 的缺省基址、三个偏移
全 0，页大小缺省 2048，头版本固定为 1；这套写法与 `edk2-msm` 自带的打包脚本一致，也是 ABL
唯一接受的形态（头版本 2 加独立 dtb 段的镜像在 DBY-W09 上不会被加载）。该格式没有 AVB footer
的位置，`avb` 段对它报错。

`super` 成员每项给出 `partition`、`group`、`source`，可选 `size`、`margin`、`readonly`。
`readonly` 缺省为 `true`；开发期写 `false` 时设备上的 dm 设备可写，配合手动 remount 推送
文件，发布载荷前恢复缺省值。

`source` 的显式引用有四种：`@rootfs` 指 mix 组装的根文件系统，`@ramdisk@`（可写
`@ramdisk:lz4`）指 bake 合成的归档，`@ingredient:<角色>[/<成员>]` 指原料目录，
`@slice:<名>` 指前面已产出的 payload。材料前缀 `file:`、`archive:`、`partition:`、`ota:`、
`edl:`、`host:` 按 pantry 的定位规则查找，其余写法按配方目录解析。

路径标记在各段的文本字段里通用：`@artifacts@`、`@prepare@`、`@mix@`、`@vendor@`、`@recipe@`、
`@device@`、`@system@`。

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

## stamp 与 serve

`stamp` 段：`{key_id, algorithm}`，密钥放在 `pantry/<设备>/keys/avb.pem`，多套写
`avb-<名字>.pem`。私钥权限须为 `0600`。

`serve` 段按通道分节，每节是一串有序步骤：

```yaml
serve:
  loader: Huawei865870_devprg.elf
  edl:
    - {flash: vendor, partition: "super:vendor"}
    - {reboot: system}
  fastboot:
    - {boot: fit, addr: "0xa6000000", staging: staging, staging_size: "255M",
       cmdline: cmdline, bootconfig: [bootconfig],
       env_part: reserved1, env_size: "0x1f000"}
```

`boot` 步骤用 `cmdline` 与 `bootconfig` 列出的文件拼出内核命令行。声明 `env_part` 与
`env_size` 时，下发会在 `bootm` 之前把只含 `bootargs` 一项的 U-Boot 环境镜像写进该分区，
脱离电脑的自启动因此使用同一份命令行；两项需要同时给出，`env_size` 与 U-Boot 的
`env_load_size` 一致。

`taste` 段：`transport` 为 `adb` 或 `ssh-usb-ecm`，`checks` 为检查项列表，每项给出 `name`、
`run`、`timeout` 与一项期望（`expect`、`expect_contains`、`expect_nonempty`）。
