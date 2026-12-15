# 触摸测试

更新时间：2026-12-15 09:53 +08:00

全屏观察与记录触摸输入的应用，用于核对触摸屏在 Android 输入层的读数：触点位置、手指大小、压力、朝向、工具类型，以及样本回报率与事件合并情况。

## 构建与安装

依赖 SDK 的 build-tools、platform `android-35` 与调试签名密钥 `~/.android/debug.keystore`。

```bash
./build.sh             # 输出 out/touch-test.apk
./build.sh --install   # 构建后 adb install -r
```

以上命令在 `tools/touch-test` 目录下执行，`--install` 由 `build.sh` 接收。

## 界面

左侧是触摸区，网格间距 100 dp。触点圆半径读取 `getToolMajor()`，该轴无读数时用 `getTouchMajor()`；圆内小圆的半径随压力变化，圆内编号用等宽字体，圆下方的文字是该指的屏幕坐标。右侧面板逐项给出：

| 读数 | 来源 |
|:--|:--|
| 设备、轴范围 | `InputManager` 与 `InputDevice.getMotionRanges()` |
| 样本 Hz | 最近 1 秒的历史样本时间戳 |
| 帧 Hz | 最近 1 秒的 `onTouchEvent` 事件时间 |
| 合并 | 每帧平均样本数，即 `historySize + 1` |
| 间隔 | 相邻样本时间差的平均、最小、最大 |
| 指针 | 每指的 raw 坐标、size、touch major/minor、tool major/minor、朝向、压力、工具类型 |

## 记录

点按「开始记录」后，每帧的每个样本、每个指针写一行 CSV，历史样本同样展开，文件位于
`/sdcard/Android/data/dev.strayloaf.touchtest/files/logs/touch-<时间戳>.csv`。

```bash
adb pull /sdcard/Android/data/dev.strayloaf.touchtest/files/logs/
```

列含义：

| 列 | 含义 |
|:--|:--|
| `t_us` | 样本时间（`MotionEvent.getEventTime()`，微秒） |
| `recv_us` | 应用收到事件的时刻（`elapsedRealtimeNanos`，微秒） |
| `action` | `getActionMasked()` |
| `device` / `source` | 输入设备 id 与事件源 |
| `pointer` / `pointers` | 指针索引与本帧指针总数 |
| `history_size` | 本帧合并的历史样本数 |
| `frame_dt_us` | 与上一帧的事件时间差 |
| `hist_dt_us` | 帧内相邻样本时间差，以 `\|` 分隔，仅本帧最早样本的 pointer 0 行填写 |
| `raw_x` / `raw_y` | 屏幕坐标。当前样本在 API 29 及以上读取 `getRawX()`、`getRawY()`；历史样本与 API 29 以下的当前样本均用视图坐标加视图偏移推算 |
| `view_x` / `view_y` | 视图坐标 |
| `pressure` / `size` | 归一化的压力与接触面积 |
| `touch_major` / `touch_minor` | 显示像素单位的接触椭圆 |
| `tool_major` / `tool_minor` | 设备像素单位的接触椭圆 |
| `orientation` | 接触椭圆朝向，弧度；`MotionEvent.getOrientation()` 返回弧度，界面转换为度显示；`AXIS_ORIENTATION` 由 InputReader 按轴量程换算，本板驱动上报的原始值为毫弧度（-1571..1571） |
| `tilt` | `AXIS_TILT`，设备无该轴时为 0 |
| `tool_type` | 1 手指、2 笔、3 橡皮、4 鼠标 |
| `sample` | 该行样本在帧内的序号，0 为最早的历史样本，`history_size` 为当前样本 |

## 已知限制

- `MotionEvent` 的事件时间为毫秒精度，240 Hz 下样本间隔量化到 4±1 ms；平均回报率可靠，瞬时抖动仅能反映趋势。微秒级时间戳、驱动原始单位与完整样本流由 [`evreader`](evreader/README.md) 从 evdev 直接读取，本板触摸屏为 `event5`、笔为 `event6`。
- `raw_x` / `raw_y` 是 InputReader 映射后的屏幕坐标，与驱动 evdev 上报值相差旋转与缩放。本板驱动在 probe 时已将坐标旋转到逻辑显示方向，两者在数值上一致。
- `touch_major` 等由 InputReader 按轴范围换算为像素；驱动未声明范围的轴读数恒为 0。
- 系统开发者选项的「指针位置」会覆盖屏幕顶部，核对界面时先关闭。
- 面板占据右侧约 40% 宽度，该区域上的触摸同样进入统计与记录。
