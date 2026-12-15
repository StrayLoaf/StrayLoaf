# 设备侧工具

更新时间：2026-12-15 09:54 +08:00

本目录的程序在设备上运行，先在主机交叉编译，再推送到设备。本文件说明调试类工具：寄存器、
刷新率、Venus 解码与 Airoha GNSS 的探针，以及 GNSS 固件下发工具。其余程序按用途列出
如下，安装脚本位于各自目录内。

| 程序 | 用途 |
|:--|:--|
| `loaf-pen.c` | 把 M-Pencil 3 的面板坐标与蓝牙 HID 报文合并为同一 uinput 设备 |
| `pen-capture.py` | 采集笔的 hidraw 原始报文，按 HID_ID 匹配节点 |
| `bt-pair-accessory.sh` | 把蓝牙键盘或笔从零配对到本机控制器 |
| `dby-powerkeyd.c` | 电源键与音量键的手势策略守护进程 |
| `wake-screen.c` | 通过 uinput 注入 `KEY_WAKEUP`，唤醒 DPMS 关闭的会话 |
| `keep-awake.c` | 用虚拟鼠标的成对相对位移重置合成器空闲计时 |
| `vibra-test.c` | 通过 evdev 播放一次 `FF_RUMBLE`，验证振动马达 |
| `resume-offset.c` | 读取 swapfile 首个数据块的物理块号，用作 `resume_offset` |
| `loaf-autobrightness-curve.py` | 把自动亮度曲线写进 KWin 的输出配置 |
| `plasma-tablet-setup.sh` | 配置虚拟键盘、触摸屏边缘手势、旋转快捷方式与自动亮度曲线 |
| `sensor-files-pull.sh` | 从 HarmonyOS 取回传感器配置与注册表 |
| `loaf-tablet/` | 平板设置后端、设置应用与系统设置的 KCM，`install.sh` 安装 |
| `loaf-alsd/` | 环境光色温服务，依赖 `tools/upstream/libssc` 的 CCT 补丁 |
| `kwin-ambient-color/` | KWin 的环境色温效果插件，`install.sh` 安装 |
| `ppd-qcom/` | power-profiles-daemon 的 qcom 驱动、drop-in 与 pacman hook |
| `dby-w09/` | 传感器 placement 覆盖文件，由 `sensor-files-pull.sh` 使用 |

## regdump

通过 `/dev/mem` 读写 32 位 MMIO 寄存器，用于显示与电源链路调试。

```bash
aarch64-linux-gnu-gcc -O2 -Wall -Wextra -static \
  tools/device/regdump.c -o regdump
scp regdump root@10.0.0.2:/usr/local/bin/
```

用法：

```bash
regdump dump 0xae00000 0x100   # 按 16 字节一行读取 256 字节
regdump poke 0xae00000         # 读取一个寄存器
regdump poke 0xae00000 0x1     # 写入并回读
```

访问目标区域需要内核放开限制。常规内核开启 `CONFIG_STRICT_DEVMEM` 时只能访问部分区域，
调试镜像可在启动参数中加入 `iomem=relaxed`。

## drm-refresh

测量当前刷新率，或切换到指定刷新率的模式并复核实际刷新率。

构建需要 libdrm 的头文件与库，做法是把设备上的 arm64 根文件系统作为 sysroot。
`toolchains/arm64-sysroot` 属于本机数据，需要自行准备：设备上装好 libdrm 开发包后取一份 `usr/include`、`usr/lib` 与
`lib -> usr/lib` 符号链接（清单与 `tools/upstream/bluez/README.md` 相同）。

```bash
SYSROOT=toolchains/arm64-sysroot
mkdir -p "$SYSROOT"
ssh root@10.0.0.2 'tar -C / -cf - usr/include usr/lib lib' | tar -C "$SYSROOT" -xf -

aarch64-linux-gnu-gcc --sysroot="$SYSROOT" \
  -I"$SYSROOT/usr/include" -I"$SYSROOT/usr/include/libdrm" \
  -L"$SYSROOT/usr/lib" -O2 -Wall -Wextra \
  tools/device/drm-refresh.c -o drm-refresh -ldrm
scp drm-refresh root@10.0.0.2:/usr/local/bin/
```

用法：

```bash
drm-refresh          # 显示状态保持原样，测量当前刷新率
drm-refresh 60 5     # 切到 60 Hz，测量后保持 5 秒再恢复
```

切换模式需要取得 DRM master。桌面合成器运行时 `drmSetMaster` 会失败，应先停止合成器，
或切换到由本工具控制的 VT。工具在切换前保存 CRTC 状态，测量结束后恢复。

## venus-drain

在 Venus 解码器上完成一轮完整的 drain：送入码流、发出 `V4L2_DEC_CMD_STOP`、等待
`V4L2_BUF_FLAG_LAST`，把结果汇总为一行统计。用于检查 drain 的 LAST 是否到达、空 CAPTURE
是否被判定为错误。

```bash
aarch64-linux-gnu-gcc -O2 -Wall -Wextra -static tools/device/venus-drain.c -o venus-drain
adb push venus-drain /data/local/tmp/
adb shell chmod +x /data/local/tmp/venus-drain
```

码流由主机上的 `tools/host/qcom/dby-w09/venus-test-clips.py` 生成，缺省产出三路 720p、60 帧的码流：
H.264 与 HEVC 是 Annex-B，VP9 是 IVF（帧表写明每帧长度），程序按帧切分后再送入；
加 `--with-1080p` 时额外生成 1080p 的 `h264-1080p.264`。

```bash
python3 tools/host/qcom/dby-w09/venus-test-clips.py --output .tmp/venus-clips
adb push .tmp/venus-clips/h264.264 .tmp/venus-clips/hevc.265 .tmp/venus-clips/vp9.ivf \
  /data/local/tmp/
```

用法（720p 码流显式给出 `--width 1280 --height 720`，缺省值按 1080p 设置；VP9 的分辨率从
IVF 头读取）：

```bash
/data/local/tmp/venus-drain --codec h264 --input /data/local/tmp/h264.264 \
  --width 1280 --height 720 --loops 3
/data/local/tmp/venus-drain --codec hevc --input /data/local/tmp/hevc.265 \
  --width 1280 --height 720 --loops 3
/data/local/tmp/venus-drain --codec vp9  --input /data/local/tmp/vp9.ivf --loops 3
```

每轮独立建立会话，结尾统计 `送入`、`完成`、`ERROR`、`LAST`、`EOS 事件` 与 `SOURCE_CHANGE`。
全部轮次收到 LAST 且无 ERROR 时返回 0。省略 `--device` 时自动查找 `card` 名含 `decoder`
的 m2m 节点。

两个队列各申请 32 片：固件在输出队列少于 32 时会零星丢帧，或把输入直接标记为
`DATACORRUPT`，这是本板固件验证过的取值。同时在途的输入另有限制（`--inflight`，
默认 8）：一次把 32 片全部交给固件，它会把所有帧作为参考帧保留，`hw_pic` 池（10 个）与
共位 MV 缓冲耗尽后停止归还输入。

`--dump FILE` 把取回的 NV12 帧按顺序落盘，配合
`tools/host/qcom/dby-w09/venus-compare-nv12.py` 与软件解码逐帧比对；码流需为无 B 帧码流
（`-bf 0`），否则设备侧帧序与解码顺序存在差异。

`--no-stop` 跳过 `V4L2_DEC_CMD_STOP`，省略 EOS 帧，用于区分固件断言来自 EOS 处理
抑或来自会话 teardown；此时无法获得 LAST，统计里的 `超时` 属正常。

`--ts` 给每个输入缓冲写入一个序号时间戳（`tv_sec` 为访问单元序号，与 Codec2 组件
的做法一致），并把每个 FBD 带回的时间戳逐行打印。固件按输入缓冲回填时间戳，一个
输入缓冲解出两帧时两帧带同一个值，这条输出用于核对帧与时间戳的对应关系。

`--stop-early` 送完最后一帧即发出 STOP，跳过等待输入缓冲全部归还；默认行为等待全部归还后
再发出。媒体框架一侧采用前者的节奏：CCodec 把访问单元按到达顺序交给组件，组件入队
完毕即发出 `V4L2_DEC_CMD_STOP`，固件往往仍在解码在途的帧。`--stop-delay MS` 反之在
发出 STOP 之前先等待一段时间，`--feed-delay MS` 给相邻两次送入留出最小间隔，两者都
用于改变固件中积压的帧数。

`--linger MS` 在 drain 结束、`STREAMOFF` 之前先停留指定的毫秒数；`--kmsg` 把
打开设备、发出 STOP、drain 结束与两次 `STREAMOFF` 记为 kmsg 标记。两者配合把
固件日志与用户态步骤记录到同一条时间线，用于判定固件断言属于哪一步：实测 VP9
的断言出现在 `STREAMOFF(OUTPUT)` 之后、停留期间未发生。

`--requeue-last` 把带 `LAST` 的那片 CAPTURE 缓冲区再次归还队列，用于验证固件是否仍留有
一片未归还的 YUV。实测固件在返回这道命令时在 `utils/src/vbuffer.c:657` 处断言，说明它
拒绝接受 EOS 之后的 YUV 缓冲区。

设备上需要用 root 运行，shell 域打开 `/dev/video*` 被 SELinux 拒绝时报告「未找到
Venus 解码器节点」：

```bash
adb root && adb shell /data/local/tmp/venus-drain --codec h264 --input /data/local/tmp/h264.264
```

ACK 6.18 上做过实测。

## v4l2-seq-probe

按 Codec2 组件的调用序列在 Venus 节点上重放一轮 ioctl，每步打印返回码与 errno。
用于框架侧建立组件失败的情形：组件只打印一行 `V4L2Decoder: ioctl() failed: VIDIOC_G_FMT`，
无法看到 errno，也无法看到当时的队列状态。

```bash
aarch64-linux-gnu-gcc -O2 -Wall -Wextra -static tools/device/v4l2-seq-probe.c -o v4l2-seq-probe
adb root && adb push v4l2-seq-probe /data/local/tmp/
adb shell /data/local/tmp/v4l2-seq-probe
adb shell /data/local/tmp/v4l2-seq-probe --codec hevc --width 1920 --height 1080
```

序列与 `recipe/dby-w09/aosp16/shared/hals/video/v4l2/V4L2Decoder.cpp` 的
`setupInputFormat()` 与 `setupInitialOutput()` 一一对应，顺序固定：订阅
`SOURCE_CHANGE`、配置输入队列、`STREAMON(OUTPUT)`、按最小分辨率配置 CAPTURE、
`G_FMT(CAPTURE)`、申请 CAPTURE 缓冲、`STREAMON(CAPTURE)`。

`--skip-streamon` 跳过 `STREAMON(OUTPUT)` 作为对照：STREAMON 把驱动的
`codec_state` 置为 `INIT`，在收到 `SOURCE_CHANGE` 之前，驱动的
`vdec_check_src_change()` 直接向 CAPTURE 的 `G_FMT` 返回 `EINVAL`。
`--memory mmap|dmabuf` 切换队列类型（组件使用 dmabuf），`--stop-on-error` 遇错即停止。

2026-12-04 的实测结果：默认序列在 `VIDIOC_G_FMT(CAPTURE_MPLANE)` 处得到
`errno=22 (Invalid argument)`，`--skip-streamon` 则全程无失败。

## venus-suite.sh

在设备上按顺序运行多路 codec，每轮先清除 `dmesg`，该轮日志写入
`/data/local/tmp/dm-<前缀>-<codec>.txt`。脚本同时打开 venus 的 `dynamic_debug`（需要内核启用
`CONFIG_DYNAMIC_DEBUG`）与固件日志等级（默认 `0x1a`，可由环境变量 `FW_LEVEL` 覆盖）。

```bash
adb push tools/device/venus-suite.sh /data/local/tmp/
adb shell 'chmod 755 /data/local/tmp/venus-suite.sh && \
  /data/local/tmp/venus-suite.sh v3 h264 hevc h264-1080p'
```

码流放在 `/data/local/tmp/clips/`，按名字读取，支持 `h264`、`h264-1080p`、`hevc`、`vp9`
四种，均由 `venus-test-clips.py` 生成：

```bash
python3 tools/host/qcom/dby-w09/venus-test-clips.py --output .tmp/venus-clips --with-1080p
adb push .tmp/venus-clips/h264.264 .tmp/venus-clips/h264-1080p.264 \
  .tmp/venus-clips/hevc.265 .tmp/venus-clips/vp9.ivf /data/local/tmp/clips/
```

`vp9` 在当前固件上会话收尾会触发固件断言，运行结束可能需要重启设备才能再次使用视频节点；
`FW_LEVEL` 设为 `0x1f` 这类高等级时，固件打印会把 720p 解码拖慢至 5 秒仅输出数帧。

## codec2-probe

沿框架的完整链路验收 Venus：经 NDK 的 MediaCodec 接口（`libmediandk`）按名称建立
`c2.v4l2.*` 组件、送入一段裸 Annex-B 码流、收取解码帧，Y 平面落盘后与软件解码逐帧比对。

```bash
NDK=/opt/android-sdk/ndk/30.0.16248370
$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android31-clang \
  -O2 -Wall -Wextra tools/device/codec2-probe.c -o codec2-probe -lmediandk -lm
adb push codec2-probe /data/local/tmp/
```

用法：

```bash
# 框架为某个 MIME 挑中的是哪个解码器（确认硬件组件的排名与可用性）
/data/local/tmp/codec2-probe --preferred video/avc

# 按名建组件并解一段 1080p 码流，Y 平面落盘
/data/local/tmp/codec2-probe --codec c2.v4l2.avc.decoder \
  --input /data/local/tmp/h264-1080p-nob.264 --width 1920 --height 1080 \
  --dump /data/local/tmp/frames.y
```

两种用法的参数各不相同：`--preferred` 只接 MIME，由框架按 `media_codecs_c2.xml` 的排名
选择组件（验证播放器的实际选择）；`--codec` 固定组件名（验证这一路），同时必须给出
`--input`、`--width` 与 `--height`，缺任何一项都会打印用法并返回 2。`--mime` 缺省按组件名
推断，`--frames` 限制收到的帧数，`--timeout` 为整轮截止时间，单位为毫秒，缺省 30000。
退出码 0 表示探测或解码成功，1 表示运行失败，2 表示用法或参数错误。

逐帧打印送入与输出的时间戳，结尾统计回绕处：`重复` 是同一 pts 出两帧的次数，`倒退`
为 pts 减小的次数。两者均应为 0。`--serial` 每送入一帧都等待一帧输出后再送入下一帧，
`--feed-delay MS` 给相邻两次送入留出最小间隔；它们用于检查固件按输入缓冲记录的
时间戳映射。

输入必须是裸 Annex-B 码流（`.264`、`.265`），容器文件先在主机上解出裸码流：
`ffmpeg -i clip.mp4 -c:v copy -f h264 clip.264`。shell 域里 `MediaExtractor` 无法解析
`/data/local/tmp` 与 `/sdcard` 上的 MP4：extractor 服务无法跨域读取这些标签。

码流按起始码切分访问单元，切分以 NAL 头为边界，末尾的 NAL 单独成帧：把最后两个
VCL NAL 合并为一个访问单元时，固件从一个输入缓冲里解出两帧，两帧携带同一个时间戳，
组件按 bitstreamId 找回 work 时第二帧无法命中，报告 `C2_CORRUPTED`。

产物是每帧一份 `width*height` 的 Y 平面，用 `--layout y` 与 ffmpeg 的软件解码比对：

```bash
ffmpeg -y -f lavfi -i testsrc2=size=1920x1080:rate=30 -frames:v 60 \
  -pix_fmt yuv420p -g 30 -bf 0 -c:v libx264 -profile:v main -f h264 \
  .tmp/venus-clips/h264-1080p-nob.264
adb push .tmp/venus-clips/h264-1080p-nob.264 /data/local/tmp/
adb pull /data/local/tmp/frames.y
ffmpeg -i .tmp/venus-clips/h264-1080p-nob.264 -pix_fmt yuv420p -f rawvideo sw.yuv
python3 tools/host/qcom/dby-w09/venus-compare-nv12.py --layout y \
  --device frames.y --reference sw.yuv --width 1920 --height 1080
```

码流同样需为无 B 帧码流（x264 加 `-bf 0`）。帧序由 `MediaCodec` 的显示顺序决定，与
`venus-drain` 直接操作 `/dev/video` 的通道无关。

## airoha-probe

判定板载 Airoha AG3335 通电后是否自行输出 NMEA，用于选定 GNSS 的接入路线：自启动
路线只需电源驱动与串口，主机下发固件的路线需要导入原厂守护与固件。

```bash
aarch64-linux-gnu-gcc -O2 -Wall -Wextra -static \
  tools/device/airoha-probe.c -o airoha-probe
adb root && adb push airoha-probe /data/local/tmp/
adb shell chmod +x /data/local/tmp/airoha-probe
adb shell /data/local/tmp/airoha-probe
```

工具先打开 `/dev/airoha_gps` 读取 DCXO 类型并使用 `0xc0ad` 通电，再按 `--baud` 的列表
逐个打开 `/dev/ttyHS1`，把读取到的原始字节按十六进制打印。识别出一句 NMEA 之后，它向
串口写入 `$PAIR021*39` 并等待三秒，回答中包含 `$PAIR021` 即表明芯片运行着主固件。

```bash
# 换串口节点或延长每个波特率的读取时长
/data/local/tmp/airoha-probe --tty /dev/ttyHS1 --seconds 5

# 芯片已由别处供电时保持电源状态，结束后也留着电
/data/local/tmp/airoha-probe --no-power --keep-power
```

退出码 0 表示接收到 NMEA（自启动路线），1 表示仅接收到二进制帧或全程静默（需要主机
下发固件），2 表示用法错误、电源控制节点打开或 ioctl 失败，或串口节点打开失败。
`--rtscts` 打开硬件流控，用于排除 CTS 持续无效导致的发送侧停滞。

实测（2026-12-06）：DCXO 类型 `1`，115200 接收到 100 字节引导阶段日志，末行 `System halt!`；
230400 与 9600 均无字节，退出码 1。

`adb root` 之后 shell 域为 permissive 的 `su`，新节点与串口无需额外 SELinux 策略。

## airoha-download

把 AG3335 的引导程序、固件与配置经 SE0 串口下发给芯片。芯片 flash 中仅有 bootloader 时，
通电后串口仅输出引导阶段日志，末行 `System halt!`，等待主机接管；本工具按其升级文档的
时序握手、关闭看门狗、送入 DA、跳转 DA、与 DA 同步，再按 4 KiB 分块写入三段镜像，最后断开连接，由
芯片复位。

```bash
aarch64-linux-gnu-gcc -O2 -Wall -Wextra -static \
  tools/device/airoha-download.c -o airoha-download
adb root && adb push airoha-download /data/local/tmp/
adb push <原厂 vendor 分区>/bin/airoha /data/local/tmp/airoha/
adb shell chmod +x /data/local/tmp/airoha-download
adb shell /data/local/tmp/airoha-download --dir /data/local/tmp/airoha
```

`--dir` 下的四份文件与写入地址：

| 文件 | 地址 | 说明 |
|:--|:--|:--|
| `slave_da_UART.bin` | 0x04204000 | 下载代理，只在本次下发期间驻留 RAM |
| `ag3335_bootloader.bin` | 0x08003000 | 引导程序 |
| `gnss_demo.bin` | 0x08013000 | 固件 |
| `gnss_config.bin` | 0x083ff000 | 配置 |

常用开关：

```bash
# 只运行到 DA 报告的 flash 基址与容量，跳过擦除与写入
/data/local/tmp/airoha-download --no-write

# 只写引导程序，保留固件与配置
/data/local/tmp/airoha-download --bootloader-only

# 打印收发字节
/data/local/tmp/airoha-download -v
```

工具先经 `/dev/airoha_gps` 断电后重新上电，并使用 `0xc0ad`、`0xc0ae` 两个 ioctl 控制电源与唤醒
线；芯片已由别处供电时使用 `--no-power` 省略这一步。握手阶段固定 115200，与 DA 同步之后改用
`--download-baud` 的取值，仅接受 115200 与 921600，缺省 921600。退出码 0 表示流程执行完毕，
写入范围由 `--no-write` 与 `--bootloader-only` 决定；1 表示芯片上报的 flash 基址与预期存在
差异、某条命令失败或文件读取失败；2 表示用法错误。

`--format` 会整片擦除 0x08000000 起的 4 MiB，分区表随之消失，之后需要另行写入
`partition_table.bin`。整片擦除仅在无法确认 flash 内容可信度时使用，常规重写使用缺省的按段
写入。
