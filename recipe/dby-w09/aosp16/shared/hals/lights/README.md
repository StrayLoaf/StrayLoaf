# vendor/lights-hal

更新时间：2026-12-15 09:51 +08:00

DBY-W09 的多色通知灯 HAL。框架按三盏逻辑灯下发状态，硬件只有一颗红绿双路
的多色灯，服务把三份请求按优先级合成为一次 sysfs 写入。

## 接口与版本

| 项 | 取值 |
|:--|:--|
| HAL | `android.hardware.light`，AIDL V2 |
| 接口 | `ILights` |
| 实例名 | `default` |
| 服务名 | `android.hardware.light.ILights/default` |
| 构建模块 | `android.hardware.lights-service.dby`（`cc_binary`，`vendor: true`） |
| 产物 | `/vendor/bin/hw/android.hardware.lights-service.dby` |
| 依赖库 | `/vendor/lib64/android.hardware.light-V2-ndk.so` |

VINTF 片段与 rc 由配方目录提供，分别铺到 `/vendor/etc/vintf/manifest/` 与
`/vendor/etc/init/`：

- `../../vendor/vintf/android.hardware.light.xml`
- `../../vendor/lights.rc`，安装名为 `lights-default.rc`

二进制安装在 `/vendor/bin/hw/android.hardware.lights-service.dby`，
`../../selinux/vendor_file_contexts` 按这个路径登记 `hal_light_default_exec` 标签。

## 逻辑灯与合成规则

`getLights()` 固定上报三盏逻辑灯，`id` 与枚举序号一致：

| id | `LightType` | 说明 |
|:--|:--|:--|
| 0 | `BATTERY` | 充电与低电量提示 |
| 1 | `NOTIFICATIONS` | 通知灯 |
| 2 | `ATTENTION` | 注意提示 |

三份状态都保存在内存里，任一次 `setLightState()` 之后按 `通知 > 注意 > 电池`
的顺序选择第一盏点亮的灯，把它的颜色与闪烁参数写入物理灯。三盏都熄灭时把物理灯
的 `trigger` 复位为 `none` 并写 `brightness` 为 0。颜色只使用红、绿两个分量，蓝
通道未贴装，白色因此落在暖白。

## 硬件通路

物理灯由内核的 `leds-qcom-lpg` 注册，设备树里 PM8150L 的 LPG 只启用红、绿两路。
7.3.4 与打了 `../../patches/0022-leds-qcom-lpg-accept-multi-color.patch` 的 6.18
都注册成 `/sys/class/leds/multicolor:status`；设备树换成 `LED_COLOR_ID_RGB` 时
驱动给出的名字是 `rgb:status`，服务对两个名字都识别，前者优先。

服务扫描 `/sys/class/leds`，要求 `multi_index` 同时包含 `red` 与 `green`，然后用
`max_brightness` 做亮度换算。写入的属性：

| 属性 | 用途 |
|:--|:--|
| `trigger` | `none`（常亮）或 `timer`（闪烁） |
| `brightness` | 恒为 `max_brightness`，熄灭时为 0 |
| `multi_intensity` | 两个十进制数，依次为红、绿分量 |
| `delay_on`、`delay_off` | 闪烁的半周期，仅 `timer` 使用 |

节点属主由 `../../vendor/ueventd.rc` 改成 `system:system` 0660；服务在 rc 里以
`system` 身份运行。`multi_index`、`max_brightness` 只读，属主保持内核默认。`ueventd.rc`
的规则只覆盖 `multicolor:status` 的 `brightness`、`multi_intensity`、`trigger`、
`delay_on` 与 `delay_off`；设备树改为 `LED_COLOR_ID_RGB` 时驱动注册成 `rgb:status`，
这五个属性需要补一份同样属主与权限的规则，否则保持 `root:root` 0644，服务以 `system`
身份写入时会被拒绝。

## SELinux

域与 exec 类型在 `../../selinux/vendor_sepolicy.cil` 里声明：

- 服务域 `hal_light_default`，进入 `hal_light` 与 `hal_light_server` 属性。
- 二进制 `hal_light_default_exec`，`vendor_file_type`，`init` 到服务域的
  过渡与读执行许可同处声明。
- `typetransition` 让 `init` 启动该二进制时切到 `hal_light_default`。

服务名的标签由平台的 `plat_service_contexts` 提供，
`android.hardware.light.ILights/default` 映射到 `hal_light_service`，vendor 侧
直接沿用。LED 属性位于通用 `sysfs` 与两路 LPG 的真实路径下，`vendor_sepolicy.cil`
按 `/devices/platform/soc@0/.../leds` 子树追加了两条 `genfscon`，标成 `sysfs_leds`；
平台的 `hal_light.te` 对这个类型的读写许可已经存在。

## 失败模式与已知限制

- 扫描无合格多色灯时 `main` 用 `LOG(FATAL)` 终止；`init` 按 `class hal` 的非 oneshot
  服务重启机制拉起服务，`shutdown critical` 只让服务在关机阶段保持运行到关机超时。
  `LightsService` 在服务缺席期间阻塞等待。排查方向是 `leds-qcom-lpg` 是否加载、
  `0022` 补丁是否生效、`multi_index` 是否含红绿两路。
- `leds` 属性写入失败只记日志，服务状态保持成功。灯的状态允许丢失，下一次
  状态变化会重写全部属性。
- 三盏逻辑灯共用一颗物理灯，同时点亮时按固定优先级只呈现一盏。
- 蓝通道与 `alpha` 字节被忽略；`FlashMode::HARDWARE` 按常亮处理，只有
  `FlashMode::TIMED` 且 `flashOnMs` 与 `flashOffMs` 都为正数时才使用 `timer`。
- 亮度按 `color` 的高位字节线性缩放到 `max_brightness`，省略 gamma 校正。
