# 视频解码探针

更新时间：2026-12-05 16:36 +08:00

一个播放器形态的探针应用：选一个视频文件，解封装、解码、上屏，把每一步的读数摊在界面上。
硬解走 MediaCodec → Codec2 → venus 内核驱动（组件名为 `c2.v4l2.*`），软解走自带解封装的
ffmpeg（libavformat + libavcodec + libswscale）。两条路径贴同一个 Surface，读数并排看。

用途是把 Venus 固件的问题定位到用户态可见的层面：某一路解不出来、画面有花块、帧数少了、
输出停滞，界面上都会直接显示出来，同时日志面板保留每个字段与每帧的耗时。

## 构建

需要 SDK 的 build-tools、platform `android-35`、NDK 与调试签名密钥 `~/.android/debug.keystore`。
软解需要的 ffmpeg 静态库不入库，第一次构建前取一份源码：

```bash
git clone --depth 1 --branch release/7.1 \
    https://github.com/FFmpeg/FFmpeg.git .tmp/ffmpeg/src
```

然后：

```bash
cd tools/video-probe
./ffmpeg/build.sh       # 编 aarch64 的 libavformat/libavcodec/libswscale/libavutil（产物在 .tmp/video-probe/ffmpeg）
./build.sh              # 输出 out/video-probe.apk
./build.sh --install    # 构建后直接 adb install -r
```

## 文件从哪来

界面上「打开」用系统的文件选择器（SAF，`content://`）；「目录」列出应用私有目录里的文件，
开发时用 adb 推过去更快：

```bash
D=/sdcard/Android/data/dev.strayloaf.videoprobe/files
adb shell mkdir -p $D
adb push clip.mkv $D/
# adb 推过去的文件属 root，应用读不到，把属主改成应用自己的 uid
UID_APP=$(adb shell dumpsys package dev.strayloaf.videoprobe | sed -n 's/.*userId=\([0-9]*\).*/\1/p')
adb shell chown -R "$UID_APP:$UID_APP" $D
```

也可以整条命令直接拉起播放，便于脚本化：

```bash
adb shell am start -n dev.strayloaf.videoprobe/.MainActivity \
    --es file /sdcard/Android/data/dev.strayloaf.videoprobe/files/h264-720p.mkv
adb shell am start -n dev.strayloaf.videoprobe/.MainActivity \
    --es engine soft \
    --es file /sdcard/Android/data/dev.strayloaf.videoprobe/files/h264-720p.mp4
```

不带 `--es file` 时也可以从别的应用「用…打开」进来。

## 界面

画面按视频宽高比留黑边。画面下面是读数块、进度条、按钮，再下面是日志面板。

| 按钮 | 作用 |
|:--|:--|
| 播放 / 暂停 | 暂停时停止送入、输出继续排空但不渲染，会话不中断 |
| 打开 | 系统文件选择器 |
| 目录 | 列出应用私有目录里的视频文件 |
| 单帧 | 暂停状态下放出下一片输出 |
| 循环 | 放完回到起点，计数器保留且 `循环` 累加 |
| 采集 | 不接 Surface，改成把 Y 平面顺序落盘（只对硬解有效） |
| 组件 | 选 MediaCodec 组件，可强制 `c2.v4l2.*` 或切到 `c2.android.*` 软件组件对照 |
| 硬解 / 软解 | 切换解码路径，切换后自动重新开始 |
| 逐帧 | 打开逐帧日志（送入/解出的每一帧） |
| 日志 | 收起或展开日志面板 |
| 导出 | 把读数块与全部日志写到私有目录 `probe-<时间戳>.log` |
| 清空 | 清掉日志与读数 |

读数块每 250 ms 刷新，会话结束时补一次最终值：

```
硬解 c2.v4l2.avc.decoder  1280x720  Surface
送入 120 · 解出 120 · 渲染 120 · 丢弃 0 · 关键帧 4
输出 30.0fps · 3.17Mbps · 解码 100.55/111.24ms · 呈现 8.2/24.0ms
位置 3.97s / 4.00s · 循环 0 · 输入 EOS
```

| 读数 | 口径 |
|:--|:--|
| 送入 | 交给解码器的输入片数（硬解按样本，软解按 packet） |
| 解出 | 解码器交回的帧数；比送入多说明组件在收尾时补帧，少则说明有丢帧 |
| 渲染 | 真正贴上屏的帧数；暂停时不再增长属于正常 |
| 丢弃 | 暂停、单帧之外被丢掉的输出；硬件路径每片都要还回去，所以这里同时说明会话没被卡住 |
| 关键帧 | 输入侧的同步样本数（硬解看 `BUFFER_FLAG_KEY_FRAME`，软解看 `frame->key_frame`） |
| 解码 | 提交输入到取回输出的耗时（硬解）、读包到取到帧的耗时（软解），给平均与最大 |
| 呈现 | 硬解取 `OnFrameRendered` 与释放时刻之差，按首帧校准（含首帧自身的延迟）；软解取 `sws_scale` 与 `ANativeWindow_unlockAndPost` 的耗时 |
| 输出 fps | 最近一个 1 秒窗口内渲染的帧数 |
| 位置 | 最后一个输出帧的 PTS |

日志面板里能看到解封装字段（含 `csd-0`/`csd-1` 的 NAL 类型与首字节）、组件能力（尺寸范围、
对齐、档次、颜色格式）、每次 `STREAMON`/`SOURCE_CHANGE`/EOS，以及硬解的输出停滞告警：

```
输出停滞 2.4s：送入 25，解出 25，渲染 25，在飞 3，输入已 EOS
```

这条告警是专门为 Venus 固件的挂住症状写的：输入还在送、输出不再回来时它每 2 秒记一次，
用来区分「固件卡住」与「组件把输出压在手里」。

## 已知现象

- 经 `MediaExtractor` 读 MP4 会在 `libstagefright` 的 `MediaBuffer::set_range` 上 `CHECK` 失败，
  进程被 SIGABRT 终止；同一份码流封成 MKV 就正常。想解 MP4 时用软解路径，ffmpeg 自己解封装，
  不经过 `media.extractor`。
- `media.extractor` 服务本身崩溃或挂住之后，`servicemanager` 里就没有这个服务了，
  `MediaExtractor.setDataSource()` 会一直等下去。`kill -9 <media.extractor pid>` 让 init 重新拉起即可。
- 硬解输出画面出现花块、色块错位时先怀疑固件：同一份码流用软解路径放一遍就能对照。
  这类现象是本工具要呈现的对象，不需要在应用侧兜底。

## 采集与比对

硬解「采集」模式下 Y 平面顺序写入
`/sdcard/Android/data/dev.strayloaf.videoprobe/files/y-<序号>.raw`（宽高取 crop 后的值），
可以拿 `tools/host/qcom/dby-w09/venus-compare-nv12.py --layout y` 与 ffmpeg 的软件解码逐帧比对：

```bash
ffmpeg -i clip.mkv -pix_fmt yuv420p -f rawvideo sw.yuv
python3 tools/host/qcom/dby-w09/venus-compare-nv12.py --layout y \
    --device y-1.raw --reference sw.yuv --width 1280 --height 720
```
