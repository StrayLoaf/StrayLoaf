# 设备侧工具

更新时间：2026-12-15 09:12 +08:00

本目录的 C 程序在设备上运行，需要交叉编译后复制到设备。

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

构建需要 libdrm 的头文件与库。使用设备上的 libdrm 时，可把 arm64 根文件系统作为
sysroot，仓库中的默认位置为 `toolchains/arm64-sysroot`：

```bash
SYSROOT=toolchains/arm64-sysroot
aarch64-linux-gnu-gcc --sysroot="$SYSROOT" \
  -I"$SYSROOT/usr/include" -I"$SYSROOT/usr/include/libdrm" \
  -L"$SYSROOT/usr/lib" -O2 -Wall -Wextra \
  tools/device/drm-refresh.c -o drm-refresh -ldrm
scp drm-refresh root@10.0.0.2:/usr/local/bin/
```

用法：

```bash
drm-refresh          # 不改变显示状态，测量当前刷新率
drm-refresh 60 5     # 切到 60 Hz，测量后保持 5 秒再恢复
```

切换模式需要取得 DRM master。桌面合成器运行时 `drmSetMaster` 会失败，应先停止合成器，
或切换到由本工具控制的 VT。工具在切换前保存 CRTC 状态，测量结束后恢复。

## venus-drain

在 Venus 解码器上执行完整的一轮「送入码流、发出 `V4L2_DEC_CMD_STOP`、等待 `V4L2_BUF_FLAG_LAST`」，
把结果汇总为一行统计。用于检查 drain 的 LAST 是否到达、空 CAPTURE 是否被判定为错误。

```bash
aarch64-linux-gnu-gcc -O2 -Wall -Wextra -static tools/device/venus-drain.c -o venus-drain
adb push venus-drain /data/local/tmp/
adb shell chmod +x /data/local/tmp/venus-drain
```

码流由 `tools/host/qcom/dby-w09/venus-test-clips.py` 生成：H.264 与 HEVC 是 Annex-B，
VP9 是 IVF（帧表写明每帧长度），程序按帧切分后再送入。用法：

```bash
/data/local/tmp/venus-drain --codec h264 --input /data/local/tmp/h264.264 --loops 3
/data/local/tmp/venus-drain --codec hevc --input /data/local/tmp/hevc.265 --loops 3
/data/local/tmp/venus-drain --codec vp9  --input /data/local/tmp/vp9.ivf   --loops 3
```

每轮独立建立会话，结尾统计 `送入`、`完成`、`ERROR`、`LAST`、`EOS 事件` 与 `SOURCE_CHANGE`。
全部轮次收到 LAST 且无 ERROR 时返回 0。不带 `--device` 时自动查找 `card` 名含 `decoder`
的 m2m 节点。

两个队列各申请 32 片：固件在输出队列不足 32 时会零星丢帧，或把输入直接标记为
`DATACORRUPT`，这是本板固件验证过的取值。同时在途的输入另有限制（`--inflight`，
默认 8）：一次把 32 片全部交给固件，它会把所有帧作为参考帧保留，`hw_pic` 池（10 个）与
共位 MV 缓冲耗尽后就不再归还输入。

`--dump FILE` 把取回的 NV12 帧按顺序落盘，配合
`tools/host/qcom/dby-w09/venus-compare-nv12.py` 与软件解码逐帧比对；码流要不带 B 帧
（`-bf 0`），否则设备侧帧序与解码顺序不同。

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

`--linger MS` 在 drain 结束、`STREAMOFF` 之前先停住指定的毫秒数；`--kmsg` 把
打开设备、发出 STOP、drain 结束与两次 `STREAMOFF` 写成 kmsg 标记，固件日志与用户态
步骤因此落在同一条时间线上。`--requeue-last` 把带 `LAST` 的那片 CAPTURE 缓冲区再还
一次队，用来验证固件手里是不是还留着一片没还的 YUV。

设备上需要用 root 运行，shell 域打开 `/dev/video*` 被 SELinux 拒绝时报告「未找到
Venus 解码器节点」：

```bash
adb root && adb shell /data/local/tmp/venus-drain --codec h264 --input /data/local/tmp/h264.264
```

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

## venus-suite.sh

在设备上按顺序运行多路 codec，每轮先清除 `dmesg`，该轮日志写入
`/data/local/tmp/dm-<前缀>-<codec>.txt`。脚本同时打开 venus 的 `dynamic_debug`（需要内核启用
`CONFIG_DYNAMIC_DEBUG`）与固件日志等级（默认 `0x1a`，可由环境变量 `FW_LEVEL` 覆盖）。

```bash
adb push tools/device/venus-suite.sh /data/local/tmp/
adb shell 'chmod 755 /data/local/tmp/venus-suite.sh && \
  /data/local/tmp/venus-suite.sh v3 h264 hevc h264-1080p'
```

码流按名字从 `/data/local/tmp/clips/` 取，支持 `h264`、`h264-1080p`、`hevc`、`vp9` 四种。
`vp9` 在当前固件上会话收尾会触发固件断言，运行结束可能需要重启设备才能再次使用视频节点；
`FW_LEVEL` 设为 `0x1f` 这类高等级时，固件打印会把 720p 解码拖慢至 5 秒仅输出数帧。

## codec2-probe

沿框架的完整链路验收 Venus：经 NDK 的 MediaCodec 接口（`libmediandk`）按名称建立
`c2.v4l2.*` 组件、送入一段视频、收取解码帧，Y 平面落盘后与软件解码逐帧比对。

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

# 按名建组件并解一段视频，Y 平面落盘
/data/local/tmp/codec2-probe --codec c2.v4l2.avc.decoder \
  --input /data/local/tmp/h264-1080p-nob.mp4 --dump /data/local/tmp/frames.y
```

`--codec` 与 `--preferred` 两者均可省略：前者固定组件名（验证这一路），后者由
框架按 `media_codecs_c2.xml` 的排名选择（验证播放器的实际选择）。`--frames` 限制收到的
帧数，`--timeout` 为整轮截止时间（默认 30 秒）。

逐帧打印送入与输出的时间戳，结尾统计回绕处：`重复` 是同一 pts 出两帧的次数，`倒退`
为 pts 减小的次数。两者均应为 0。`--serial` 每送入一帧都等待一帧输出后再送入下一帧，
`--feed-delay MS` 给相邻两次送入留出最小间隔；它们用于检查固件按输入缓冲记录的
时间戳映射。

码流按起始码切分访问单元，切分以 NAL 头为边界，末尾的 NAL 单独成帧：把最后两个
VCL NAL 合并为一个访问单元时，固件从一个输入缓冲里解出两帧，两帧携带同一个时间戳，
组件按 bitstreamId 找回 work 时第二帧无法命中，报告 `C2_CORRUPTED`。

产物是每帧一份 `width*height` 的 Y 平面，用 `--layout y` 与 ffmpeg 的软件解码比对：

```bash
ffmpeg -i h264-1080p-nob.mp4 -pix_fmt yuv420p -f rawvideo sw.yuv
python3 tools/host/qcom/dby-w09/venus-compare-nv12.py --layout y \
  --device frames.y --reference sw.yuv --width 1920 --height 1080
```

码流同样要不带 B 帧。帧序对齐靠 `MediaCodec` 的显示顺序，与 `venus-drain` 的直连
路径无关。

## airoha-probe

判定板载 Airoha AG3335 通电后是否自行输出 NMEA，用来选定 GNSS 的接入路线：自启动
路线只需电源驱动与串口，主机下发固件的路线要导入原厂守护与固件。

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

# 芯片已由别处供电时不动电源，结束后也留着电
/data/local/tmp/airoha-probe --no-power --keep-power
```

退出码 0 表示接收到 NMEA（自启动路线），1 表示仅接收到二进制帧或全程静默（需要主机
下发固件），2 表示用法或设备节点错误。`--rtscts` 打开硬件流控，用于排除 CTS 持续无效
导致的发送侧停滞。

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
# 只走到 DA 报告的 flash 基址与容量，不擦除也不写镜像
/data/local/tmp/airoha-download --no-write

# 只写引导程序，不动固件与配置
/data/local/tmp/airoha-download --bootloader-only

# 打印收发字节
/data/local/tmp/airoha-download -v
```

工具先经 `/dev/airoha_gps` 断电后重新上电，并使用 `0xc0ad`、`0xc0ae` 两个 ioctl 控制电源与唤醒
线；芯片已由别处供电时使用 `--no-power` 省略这一步。握手阶段固定 115200，与 DA 同步之后改用
`--download-baud` 的取值，仅接受 115200 与 921600，缺省 921600。退出码 0 表示三段镜像写入完毕，
1 表示芯片上报的 flash 基址与预期不一致或某条命令失败，2 表示用法错误。

`--format` 会整片擦除 0x08000000 起的 4 MiB，分区表随之消失，之后需要另行写入
`partition_table.bin`。整片擦除仅在 flash 内容不可信时使用，常规重写使用缺省的按段写入。
