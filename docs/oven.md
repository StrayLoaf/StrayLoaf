# 加工段

`oven` 把 recipe、ingredient 与 pantry 变成 loaf。阶段固定为四个，串行执行：

| 阶段 | 动作 | 中间产物 |
|:--|:--|:--|
| `prepare` | 校验原料、展开源码、叠加补丁、生成配置 | `out/oven/<配方>/prepare/src/`、`patches.applied`、`crumb.json` |
| `mix` | 编译内核、U-Boot、自编 HAL 与覆盖包，组装根文件系统 | `mix/build/`、`mix/artifacts/`、`mix/rootfs/`、`mix/log/` |
| `bake` | 按 slice 打包各片 payload | `bake/payloads/<slice>/`、`bake/its/`、`bake/ramdisk*` |
| `pack` | 组装 loaf、写成品 crumb、算 `loaf_id`、归档 | `out/loaf/<设备>-<系统>-<id8>/` 与同名 `.tar.zst` |

## crumb 与复用

每个阶段目录内有一份 `crumb.json`，记录输入摘要与工具版本，失败时带错误。`--resume` 按它
判定能否复用：输入与工具皆未变动时跳过该阶段，其余情况整阶段重做。

`prepare` 的输出按原料分开记指纹（`output.units`），mix 只把某单元自己那一条放进它的输入
指纹：改一个 HAL 的源码时只有这个单元重编。单元的完成记录另在 `mix/units.json`，中途终止
后 `--resume` 接着用剩下的产物；每个单元另记自己的 `elapsed_s` 与这一次的编译缓存命中数。

阶段的 `crumb.json` 带一份 `metrics`：CPU 时间、进程树读写字节、内存峰值与产物实占增量。
这些数字只作观察，不参与复用判定；`-v` 下终端另打印一张汇总表。读写字节按固定间隔采样本
进程的进程树，存活期短于采样间隔的进程漏记，经 iSCSI 或 NFS 挂载的原料树只体现在逻辑
字节里。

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

`build.script` 的单元把整套构建交给配方给的脚本：`mix` 在铺好的源码树里以
`bash <脚本> <参数...>` 执行，工作目录为源码树根，环境由 `crumb.kernel_env()`、工具链与
`build.env` 合并而成，日志写 `log/<单元>.log`。脚本以非零退出时终止并附日志尾部，`outputs`
与 `build.cache` 的用法与其他单元相同。脚本路径先按配方目录、再按仓库根解析，
`tools/host/qcom/edk2-build.sh` 这类仓库内共用的脚本因此不必复制进配方目录。脚本内容与
`build.files` 的来源内容一起计入单元与阶段指纹，改一行脚本即重做 mix。

声明 `build.cache: true` 的 make 类单元走 `cache/` 下的共享 ccache：`cache/ccache-bin/` 是伪装
目录，编译器名指向 ccache，内核 Makefile 里写死的 `CC` 与 `HOSTCC` 不用改。缓存上限与压缩在
`cache/ccache/ccache.conf`，首次使用时铺默认值；命中与未命中数记进 mix crumb 的 `cache`
字段。`--no-cache` 临时关掉，`gloves prune --cache` 清空缓存。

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
