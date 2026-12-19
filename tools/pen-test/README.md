# 手写笔测试

更新时间：2026-12-19 10:53 +08:00

全屏手写笔采集与观察应用，接收标准 `MotionEvent` 的悬停、接触、压力与工具类型，
把每帧及其历史样本展开写入 CSV，供主机脚本量化轨迹噪声与压力抖动。与
[`touch-test`](../touch-test/README.md) 的触摸方案相比，本应用单独观察笔设备，
同时保留悬停轨迹与输入层重采样信息。

## 构建与安装

依赖 SDK 的 build-tools、调试签名密钥 `~/.android/debug.keystore` 与 API 36 的
`android.jar`。仓库机器优先取 AOSP 的 `prebuilts/sdk/36/public/android.jar`，缺失时
退回 SDK 中最高版本的 platform。

```bash
./build.sh                  # 输出 out/pen-test.apk
./build.sh --install --launch
```

以上命令在 `tools/pen-test` 目录下执行。应用启动后自动开始记录，退出前台时刷新并关闭
当前文件；`停止记录` 与 `开始记录` 切换会话。

## 界面与测试动作

左侧画布实时绘制悬停轨迹（蓝色细线）、接触笔画（笔为青色、橡皮为橙色、手指为绿色）
与当前指针的坐标、压力圈；右侧面板列出设备、动作、采样间隔、压力历史、记录文件路径。
底部按钮提供记录切换、阶段标记、清空画布与退出。阶段标记写入 CSV 注释行，用于按
动作分段。

建议按下面的顺序完成一轮采集，每段之间停顿约 0.5 秒：

1. 将笔悬停在屏幕上方约 5 mm 处，缓慢横向移动一个来回。
2. 轻压慢速画三条水平直线，每条约 20 cm；随后快速画两条斜线。
3. 以中等压力画一个圆与一段波浪线。
4. 在屏幕空白处轻触并保持 2 秒，逐渐加大压力到重压并保持 2 秒，随后抬笔。
5. 笔身双击切换到橡皮，画一小段后再次双击切回笔尖。
6. 需要分段时在每步之间点按「标记阶段」；手指点击会被工具类型过滤，不进入分析段。

## 日志

文件位于 `/sdcard/Android/data/dev.strayloaf.pentest/files/logs/pen-<时间戳>.csv`：

```bash
adb pull /sdcard/Android/data/dev.strayloaf.pentest/files/logs/ .
```

表头给出屏幕与设备量程，`# mark` 给出阶段标记的单调时钟微秒。数据列：

| 列 | 含义 |
|:--|:--|
| `frame` | 应用收到的 `MotionEvent` 序号 |
| `t_us` | 样本事件时间（`getEventTime()` 毫秒换算微秒） |
| `recv_us` | 应用收到该帧的单调时钟（`System.nanoTime()` 微秒） |
| `action` | `MotionEvent.getActionMasked()`：0 DOWN、1 UP、2 MOVE、7 HOVER_MOVE、9/10 HOVER_ENTER/EXIT |
| `device` / `source` | 输入设备 id 与 source 位掩码 |
| `pointer` / `pointers` | 指针索引与本帧指针数 |
| `history_size` | 本帧合并的历史样本数，总样本数为 `history_size + 1` |
| `frame_dt_us` | 与上一帧事件时间差 |
| `hist_dt_us` | 本帧内历史样本间隔，仅首样本行填写 |
| `raw_x` / `raw_y` | API 29 的 `getRawX/Y(pointer)` 屏幕坐标 |
| `view_x` / `view_y` | 视图坐标，全屏布局下与屏幕坐标一致 |
| `pressure` | 归一化压力 0..1，6 位小数 |
| `size` / `touch_major` / `touch_minor` / `tool_major` / `tool_minor` | 接触面积与椭圆 |
| `orientation` / `tilt` / `distance` | 轴向读数；设备未声明时为 0 |
| `tool_type` | 1 手指、2 笔、3 鼠标、4 橡皮、5 手掌，取自 `MotionEvent` 常量 |
| `button_state` / `meta_state` / `flags` / `edge_flags` / `action_button` | 事件状态位 |
| `sample` | 本帧样本序号，0 为最早的历史样本，`history_size` 为当前样本 |

输入层 `InputConsumer` 默认开启触摸重采样：在原始样本之间插入屏幕刷新时刻的线性插值
样本，坐标会偏离驱动 0.125 px 网格，压力沿用上一样本。应用在 API 34 及以上调用
`requestUnbufferedDispatch(SOURCE_CLASS_POINTER)` 关闭重采样与批次合并，采集驱动事件序列；
旧版本或未关闭时，分析脚本按网格识别重采样样本并单独报告数量。

## 分析

```bash
python3 tools/pen-test/analyze.py path/to/pen-*.csv
python3 tools/pen-test/analyze.py path/to/pen-*.csv \
    --evreader path/to/evreader.csv
```

脚本用 7 点局部多项式按实际时间戳拟合残差：坐标统计只使用坐标发生更新的原始样本，
压力统计只使用压力发生更新的样本，避免压力与坐标两条上报链路互相混入。输出接触笔画与
悬停轨迹表：样本、坐标更新、压力更新、重采样数、坐标更新率与事件率、路径、净位移、
步长、x/y/径向抖动 RMS（px 与驱动原始单位）、p95/最大值、离群点数、相对直线的偏差、
压力范围与压力抖动 RMS。静止保持段（坐标包围盒 ≤ 40 px 且时长 ≥ 400 ms）单独列出
坐标标准差。同时给出帧间隔、每帧历史样本数、`recv_us - t_us` 投递延迟与重采样比例。

`--evreader` 读取 [`touch-test/evreader`](../touch-test/evreader/README.md) 同时采集的
原始驱动流，按相同的局部多项式计算残差并以像素换算后并列展示。应用流抖动与 evreader
接近时，噪声位于输入层之前；应用流明显更大时，继续检查 InputReader 映射、事件合并与
投递路径。满量程 4095 的压力原始单位换算为 `pressure * 4095`。

原始 evdev 采集在 root shell 中运行：

```bash
adb push tools/touch-test/evreader/out/evreader /data/local/tmp/
adb shell 'chmod 755 /data/local/tmp/evreader'
adb shell '/data/local/tmp/evreader -n "Novatek N9Z Stylus" -d 120 \
    -o /data/local/tmp/pen-evreader.csv'
adb pull /data/local/tmp/pen-evreader.csv
```

## 合成自测

`inject/peninject.c` 用 `/dev/uinput` 建立虚拟单点手写笔，注入固定悬停、压力递增与橡皮
序列，用于验证应用记录链路与重采样识别。该序列仅用于核对解析，噪声水平由固定扰动值
决定，不能代表实际手写笔。

```bash
cd tools/pen-test/inject && ./build.sh
adb push out/peninject /data/local/tmp/
adb shell 'chmod 755 /data/local/tmp/peninject'
adb shell /data/local/tmp/peninject -a 800
```

注入完成后按 HOME 让应用刷新日志，再拉取 CSV 运行分析。

## 已知限制

- 应用进程无法直接打开 `/dev/input/event*`，原始驱动单位、微秒时钟与驱动完整样本流
  由 root shell 的 `evreader` 补充。
- 旧版 Android 输入层没有 `MotionEvent.isResampled()` 公共接口，重采样样本按 0.125 px
  网格识别；API 34 及以上由应用关闭重采样。若未来驱动坐标分辨率改变，需要同步更新
  分析脚本的网格常量。
- 旧日志如含 `InputConsumer` 重采样，静止保持段的插值样本会沿用旧压力值，
  压力抖动以 `evreader` CSV 为准；新版应用已关闭重采样。
- 压力轴的 `getPressure()` 已归一化，原始压力由 `pressure * 4095` 反推；精确值以
  `evreader` CSV 的 `pressure` 列为准。
