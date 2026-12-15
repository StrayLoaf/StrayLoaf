# evreader

更新时间：2026-12-15 09:53 +08:00

直接读取 evdev 触摸设备，把驱动上报的原始样本流写为 CSV。用于补充应用侧 `MotionEvent` 无法看到的三类数据：微秒时间戳、驱动整数单位的轴读数、以及 InputReader 丢弃或未投递给应用的样本。

应用进程以 `untrusted_app` 运行，无法打开 `crw-rw---- root:input` 的 `/dev/input/event*`，`adb root` 仅将 adbd 切换为 root，应用权限保持原样。因此采集由 root shell 里的独立进程完成，与应用 CSV 按时间配对。

## 构建与运行

依赖 SDK 的 NDK，无需 Gradle 与 CMake。

```bash
./build.sh                                   # 输出 out/evreader 与 out/evinject
adb push out/evreader /data/local/tmp/
adb shell chmod 755 /data/local/tmp/evreader
```

以上命令在 `tools/touch-test/evreader` 目录下执行。自测同样直接运行脚本，见下文的「自测」一节。

本板的触摸屏是 `event5`（`Novatek N9Z Touchscreen`），笔是 `event6`。设备节点序号可能发生变化，使用 `-l` 或 `-n` 按名称选择：

```bash
adb shell /data/local/tmp/evreader -l                        # /dev/input 下的设备
adb shell /data/local/tmp/evreader -n N9Z -d 30 -o /data/local/tmp/touch.csv
adb shell /data/local/tmp/evreader -p /dev/input/event6 -d 30 -o /data/local/tmp/pen.csv
adb pull /data/local/tmp/touch.csv
```

`-W 秒数` 让程序等待设备出现（热插拔、uinput 虚拟设备均适用），`-d 秒数` 在到达设定时长后结束，`-r` 逐条打印 `type/code/value` 便于临时核对，输出与 `getevent -lt` 同构但时间单位为微秒。

## 列含义

每行对应一个 `SYN_REPORT` 里处于按下或本帧有更新的 slot。

| 列 | 含义 |
|:--|:--|
| `t_us` | 内核 `struct input_event.time`，`CLOCK_REALTIME`，微秒 |
| `mono_us` | 读到该事件的时刻，`CLOCK_MONOTONIC`，微秒 |
| `lat_us` | `mono_us` 减去换算到 monotonic 的 `t_us`，即内核上报到用户态读到的延迟 |
| `dt_us` | 与上一帧 `t_us` 之差，仅首行有意义 |
| `slot` | `ABS_MT_SLOT` 的槽位 |
| `pointers` | 本帧按下的 slot 数 |
| `tracking_id` | `ABS_MT_TRACKING_ID`，负值表示抬起，该行保留最后坐标 |
| `x` / `y` | `ABS_MT_POSITION_X/Y`，驱动单位（本板 0..20479 与 0..12799） |
| `pressure` | `ABS_MT_PRESSURE`，0..255 |
| `touch_major` / `touch_minor` | `ABS_MT_TOUCH_MAJOR/MINOR`，0..2040 |
| `orientation` | `ABS_MT_ORIENTATION`，-1571..1571 |
| `btn_touch` | `BTN_TOUCH` 的当前值 |
| `tool` | 工具类型：1 手指、2 笔、3 橡皮，来自 `BTN_TOOL_PEN`/`BTN_DIGI` 与 `BTN_TOOL_RUBBER`，数值与 `MotionEvent` 的 tool type 一致 |
| `fresh` | 该 slot 在本帧是否收到更新；0 表示沿用上一帧的值 |

表头以 `#` 开头，给出设备名、时钟换算偏移 `offset_us`、各轴量程与协议类型。`offset_us` 将 `t_us` 换算成 monotonic：`ev_mono_us = t_us - offset_us`，可与应用 CSV 的 `t_us`（`MotionEvent.getEventTime()`）逐样本相减得到应用侧延迟。

## 解析范围

- 多指按 MT 协议 B 处理：`ABS_MT_SLOT` 选择槽位，`ABS_MT_TRACKING_ID` 的负值表示抬起。协议 A（无 `ABS_MT_SLOT`）的设备报错并退出。
- 单点设备按 `ABS_X/ABS_Y`、`ABS_PRESSURE`、`BTN_TOUCH` 处理，固定写入 slot 0。
- 一次仅采集一个设备节点。触屏与笔同时需要时运行两个进程，各写入一个文件。
- 内核环形缓冲区溢出时收到 `SYN_DROPPED`，此时 slot 状态可能失真，需要在原始模式中排查。

## 自测

`test/evinject.c` 使用 `/dev/uinput` 建立一个量程与本板触屏一致的虚拟多点触摸屏，注入 6 帧固定序列（单指按下、移动、第二指按下、双指同帧更新、依次抬起），`test/self-test.sh` 推送两个程序、采集 CSV、再用 `test/check.py` 逐行核对坐标、压力、椭圆、`tracking_id`、`fresh` 与帧间隔。注入经过 uinput 与内核 input core，与物理触摸同一条链路，仅数值为预定值。

```bash
./test/self-test.sh
```

`evinject -c 次数` 重复整串序列并递增 tracking id，用于压测 `evreader -d` 在事件稠密时的截止；`-a 毫秒数` 调整建立节点后等待读取端接入的时长。

设备需要 adbd 以 root 运行（`ro.debuggable=1` 时 `adb root` 即生效）才能打开 `/dev/uinput`。
