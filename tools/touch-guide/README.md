# 触摸采样引导

更新时间：2026-12-15 09:53 +08:00

全屏引导应用，引导操作者按要求在指定位置按住指定时长。用于测量触摸驱动的静止噪声：位置与时长由应用给出，落点与阶段切换时刻由应用记录，避免人工目测带来的偏差。

## 构建、安装与启动

依赖 SDK 的 build-tools、platform `android-35` 与调试签名密钥 `~/.android/debug.keystore`。构建 `framesave` 另需 SDK 中的 NDK，可用 `NDK_VERSION` 指定版本，缺省选用已安装版本中最新且带 `aarch64-linux-android24-clang` 的一个。

```bash
./build.sh                              # 输出 out/touch-guide.apk
./build.sh --install --launch           # 安装并启动
```

以上命令在 `tools/touch-guide` 目录下执行，`build.sh` 把参数原样接收。

## 流程

共 8 个靶位，围绕屏幕中心按约一个电极间距铺开：中心（第 1 与第 8 次）、左右上下各 48 px、主对角线两端 ±48 px。每次：

1. 圆环显示靶心，将一根手指放入圆环即开始计时（单指、质心落在环内 110 px）
2. 按住 5 秒，进度环完成时闪烁提示抬起
3. 抬起后休息 3 秒，自动切换到下一个靶位

中途提前抬起会作废本次，在原位重新开始。全部完成显示「全部完成」。阶段切换另有提示音与振动，本板音频链尚未就绪时仅有视觉与振动。

落点精度无强制要求，按住期间保持静止为硬性要求；实际落点与偏离记录在日志与界面右下角。

## 原始帧采集

驱动提供两个只读属性：`frame_seq`（自增序号）与 `last_frame`（最近一帧原始数据）。同目录下的 `framesave` 按毫秒级轮询序号，序号变化后读取一帧，读前读后各记录一次序号，判断是否被中断线程改写。实测 120.0 帧/秒。

```bash
./framesave/build.sh
adb push framesave/out/framesave /data/local/tmp/
adb shell chmod 755 /data/local/tmp/framesave
adb shell /data/local/tmp/framesave -i /sys/bus/spi/devices/spi14.0 -d 30 -o /data/local/tmp/frames.bin
```

输出为 `u64 单调微秒 + u32 长度 + 帧内容` 的重复记录；帧内容与 `evreader` 的原始数据同构，节点从偏移 6 开始，3203 字节手指帧共 1598 个 16 位小端节点，基准值 `0x8000`。`framesave` 与 `evreader` 可以同时运行，前者供节点级算法调参，后者提供上报值。

## 日志

`/sdcard/Android/data/dev.strayloaf.touchguide/files/logs/guide-<时间戳>.csv`：

| 列 | 含义 |
|:--|:--|
| `mono_us` | 阶段切换时刻，`System.nanoTime()`，即 `CLOCK_MONOTONIC` 微秒 |
| `event` | `size`、`down`、`down_far`、`abort`、`hold_end`、`up`、`ready`、`done` |
| `step` | 第几次，从 1 开始 |
| `target_x` / `target_y` | 该次靶心坐标，逻辑屏幕像素 |
| `touch_x` / `touch_y` | 事件发生时的触点坐标 |
| `note` | `hold_end` 行给出 `n`、均值与标准差 |

`mono_us` 与 [`evreader`](../touch-test/evreader/README.md) 的 `mono_us` 同一时钟，可直接按窗口切分 evdev 采集，无需人工对表。

## 已知限制

- 全屏窗的视图坐标等于逻辑屏幕坐标（实测 `# display 2560x1600`），靶心坐标即上报坐标；系统栏需要隐藏，否则上下出现偏移。
- 手指压在玻璃上会缓慢滑动，5 秒内可达 20 px，属于真实位移，与噪声无关。分析时先去除慢趋势，再观察高频分量。
- 应用侧样本为 `MotionEvent`，包含输入层每帧插值的样本；驱动原始帧使用 `evreader` 同时采集。
