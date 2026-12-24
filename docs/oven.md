# 加工段

更新时间：2026-12-24 19:20 +08:00

`oven` 按配方把 ingredient 与 pantry 材料加工成 loaf。阶段固定为四个，串行执行：

| 阶段 | 动作 | 中间产物 |
|:--|:--|:--|
| `prepare` | 校验原料、展开源码、叠加补丁 | `out/oven/<配方>/prepare/` |
| `mix` | 编译内核、U-Boot、树外模块、自编 HAL 与覆盖包，组装根文件系统 | `out/oven/<配方>/mix/` |
| `bake` | 打包各切片 payload，按需合成 ramdisk | `out/oven/<配方>/bake/` |
| `pack` | 组装 loaf、写入 crumb、归档 | `out/loaf/<设备>-<系统>-<id8>/` 与同名 `.tar.zst` |

配方顶层 `stages` 声明阶段范围，缺省包含四阶段。基座配方声明 `[prepare, mix]`；请求超出范围的阶段时给出警告并跳过，执行完 `mix` 后正常退出。配方未声明的段省略对应产物。

## 复用与依赖

每个阶段目录包含 `crumb.json`，记录输入摘要、工具版本、源码指纹与错误。`gloves bake --resume` 按 crumb 跳过输入未变的阶段，其余阶段重做。中间产物位于 `out/oven/<配方>/<阶段>/`；复用判定只读取 crumb 记录。

`depends` 中被 `@artifacts:<配方>@` 引用的配方在父配方进入 `mix` 前自动执行，阶段范围按依赖配方的 `stages` 声明。依赖沿用父配方的 `profile`、`--answer` 与 `--hal`，产物与明细写入依赖自己的阶段目录；仅用于查找 esp 表的依赖排除在自动烘烤流程之外。

## 编译

`mix` 按配方声明的 `build` 段与 `modules` 执行构建；构建字段见 [recipe.md](recipe.md)。`build.soong`、`build.apk`、`build.script`、`build.dkms` 与 `build.kbuild` 包含五种构建后端，每个单元选择一种。

自编 HAL 使用 `--hal source` 时在 AOSP 树中按 `build.soong` 或 `build.script` 编译；使用 `--hal prebuilt` 时从 `pantry/hal/prebuilt/` 下对应单元目录导入产物，跳过 AOSP 树与编译。预制目录形状与 `out/oven/<配方>/mix/artifacts/<角色>/` 相同：先以 `source` 途径完成一次构建，再把整个角色目录复制到配方 `prebuilt` 指向的位置。刷新后执行 `gloves bake <配方> --hal prebuilt --dry-run` 核对目录完整性。

内核模块、树外模块、编译缓存与签名行为在配方字段中声明，构建实现位于 `oven/` 与相关脚本。

## 交付包

```
out/loaf/dby-w09-archlinux-3f9a1c02/
├── crumb.json
├── .build-number
├── fit/
│   ├── payload.itb
│   └── crumb.json
└── rootfs/
    ├── payload.img
    └── crumb.json
out/loaf/dby-w09-archlinux-3f9a1c02.tar.zst
```

crumb 记录配方全名、设备与系统、各片哈希与尺寸、原料版本与来源；声明 `stamp` 段时包含印章与签名，未声明时 `stamp.algorithm` 记为 `none`。

`gloves verify` 重算 payload 哈希并与 crumb 对照；`gloves serve` 在下发前执行同样核对；`gloves prune` 按构建序号清理旧 loaf 与归档，保留 `out/oven` 阶段目录。
