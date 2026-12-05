// SPDX-License-Identifier: GPL-3.0-or-later
package dev.strayloaf.videoprobe;

import android.content.ContentResolver;
import android.graphics.Rect;
import android.media.Image;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaExtractor;
import android.media.MediaFormat;
import android.net.Uri;
import android.os.Handler;
import android.os.SystemClock;
import android.os.ParcelFileDescriptor;
import android.view.Surface;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.ArrayDeque;
import java.util.HashMap;
import java.util.Locale;
import java.util.Map;

/**
 * 一次解码会话：解封装、建组件、喂帧、渲染。
 *
 * 整个会话在一条线程上同步推进，送入与取回交替进行，在飞片数限在 MAX_INFLIGHT；
 * MediaCodec 在 Surface 模式下不按 PTS 定速，渲染节奏因此由这里按 PTS 自己排。
 */
final class VideoPlayer implements Runnable, SoftPlayback.Controls {

    interface Listener {
        void onTrack(String mime, String codecLabel, int width, int height, long durationUs);

        void onOutputFormat(MediaFormat format);

        void onStats(String text);

        void onPosition(long positionUs, long durationUs);

        void onFinished(String reason);
    }

    private static final int MAX_INFLIGHT = 8;
    private static final long DEQUEUE_TIMEOUT_US = 10_000;
    private static final long STATS_PERIOD_MS = 250;
    private static final long STALL_WARN_MS = 2_000;

    private final ContentResolver resolver;
    private final ProbeLog log;
    private final Listener listener;
    private final Handler ui;

    private final Uri uri;
    private final Surface surface;
    private final String codecName;
    private final float speed;
    private final File dumpFile;
    private final boolean soft;
    private volatile boolean loop;
    private volatile boolean verbose;

    private SessionStats stats;

    private volatile boolean stopRequested;
    private volatile boolean paused;
    private volatile int stepBudget;
    private volatile long seekUs = -1;
    private volatile boolean reanchor = true;

    private final ArrayDeque<long[]> renderQueue = new ArrayDeque<>();
    /** OnFrameRendered 的 nanoTime 与 elapsedRealtimeNanos 不同源，首帧记下差值当基准。 */
    private long presentClockOffset = Long.MIN_VALUE;
    private final Map<Long, Long> submitNanos = new HashMap<>();

    VideoPlayer(ContentResolver resolver, ProbeLog log, Listener listener, Handler ui,
                Uri uri, Surface surface, String codecName, boolean loop, float speed,
                File dumpFile, boolean verbose, boolean soft) {
        this.resolver = resolver;
        this.log = log;
        this.listener = listener;
        this.ui = ui;
        this.uri = uri;
        this.surface = surface;
        this.codecName = codecName;
        this.loop = loop;
        this.speed = speed;
        this.dumpFile = dumpFile;
        this.verbose = verbose;
        this.soft = soft;
    }

    void setPaused(boolean value) {
        if (paused && !value) {
            reanchor = true;
        }
        paused = value;
        log.info(value ? "暂停：停止送入，输出仍然排空但不渲染" : "继续播放");
    }

    @Override
    public boolean isPaused() {
        return paused;
    }

    void setLoop(boolean value) {
        loop = value;
        log.info(value ? "循环打开" : "循环关闭");
    }

    void setVerbose(boolean value) {
        verbose = value;
    }

    void step() {
        stepBudget++;
        paused = true;
        reanchor = true;
    }

    void seekTo(long positionUs) {
        seekUs = Math.max(0, positionUs);
    }

    void stop() {
        stopRequested = true;
    }

    void stopAndJoin(long millis) {
        stopRequested = true;
        Thread self = Thread.currentThread();
        if (self == runningThread) {
            return;
        }
        if (runningThread != null) {
            try {
                runningThread.join(millis);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        }
    }

    private Thread runningThread;

    @Override
    public void run() {
        runningThread = Thread.currentThread();
        String reason;
        if (soft) {
            reason = "软解结束";
            try {
                new SoftPlayback(resolver, log, listener, ui, this, uri, surface, speed, loop)
                        .run();
                reason = stopRequested ? "已停止" : "播放结束";
            } catch (Throwable t) {
                log.error("软解失败: " + t);
                reason = "失败: " + t;
            } finally {
                runningThread = null;
                final String done = reason;
                ui.post(() -> listener.onFinished(done));
            }
            return;
        }
        reason = "结束";
        MediaExtractor extractor = null;
        MediaCodec codec = null;
        FileDataSource source = null;
        FileOutputStream dump = null;
        try {
            extractor = new MediaExtractor();
            source = FileDataSource.open(resolver, uri);
            log.info("解封装：进程内插件（MediaDataSource），" + source.getSize()
                    + "B，来源 " + uri);
            extractor.setDataSource(source);

            StringBuilder tracks = new StringBuilder("容器共 ")
                    .append(extractor.getTrackCount()).append(" 条轨道");
            int track = -1;
            for (int i = 0; i < extractor.getTrackCount(); i++) {
                MediaFormat candidate = extractor.getTrackFormat(i);
                tracks.append("\n  #").append(i).append(' ')
                        .append(FormatDump.oneLine(candidate));
                if (track < 0 && candidate.getString(MediaFormat.KEY_MIME).startsWith("video/")) {
                    track = i;
                }
            }
            log.info(tracks.toString());
            if (track < 0) {
                throw new IOException("没有视频轨道");
            }

            MediaFormat format = extractor.getTrackFormat(track);
            extractor.selectTrack(track);
            String mime = format.getString(MediaFormat.KEY_MIME);
            log.info("选中轨道 #" + track + "，字段如下:\n" + FormatDump.describe(format));

            int width = (int) FormatDump.number(format, MediaFormat.KEY_WIDTH, 0);
            int height = (int) FormatDump.number(format, MediaFormat.KEY_HEIGHT, 0);
            long durationUs = (long) FormatDump.number(format, MediaFormat.KEY_DURATION, 0);
            float frameRate = (float) FormatDump.number(format, MediaFormat.KEY_FRAME_RATE, 0);

            codec = codecName == null
                    ? MediaCodec.createDecoderByType(mime)
                    : MediaCodec.createByCodecName(codecName);
            String label = codec.getName() + (codecName == null ? "（框架按 MIME 挑选）" : "（界面指定）");
            log.info("解码组件 " + label);
            try {
                log.info("组件能力:\n" + CodecCatalog.describe(codec.getCodecInfo(), mime));
            } catch (IllegalArgumentException e) {
                log.warn("读不到组件能力: " + e.getMessage());
            }

            if (surface != null) {
                codec.configure(format, surface, null, 0);
                log.info("输出目标 Surface，缓冲区由组件与显示栈直接交接");
            } else {
                format.setInteger(MediaFormat.KEY_COLOR_FORMAT,
                        MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible);
                codec.configure(format, null, null, 0);
                dump = new FileOutputStream(dumpFile);
                log.info("采集模式：不接 Surface，Y 平面顺序写入 " + dumpFile);
            }
            codec.start();
            if (surface != null) {
                codec.setOnFrameRenderedListener(this::onFrameRendered, ui);
            }
            log.info("组件已启动，开始送入码流");

            final String trackMime = mime;
            final String trackCodec = codec.getName();
            ui.post(() -> listener.onTrack(trackMime, trackCodec, width, height, durationUs));

            SessionStats stats = new SessionStats("硬解 " + codec.getName(), width, height,
                    durationUs, frameRate, surface != null);
            this.stats = stats;
            // 样本缓冲区按 max-input-size 的若干倍开，H.264 关键帧往往比它更大
            int maxInputSize = (int) FormatDump.number(format, MediaFormat.KEY_MAX_INPUT_SIZE, 0);
            int sampleBytes = Math.max(maxInputSize * 4, 8 << 20);
            decodeLoop(codec, extractor, stats, dump, sampleBytes);
            reason = stopRequested ? "已停止" : "播放结束";
        } catch (Exception e) {
            java.io.StringWriter trace = new java.io.StringWriter();
            e.printStackTrace(new java.io.PrintWriter(trace));
            log.error("解码失败: " + e + "\n" + trace);
            reason = "失败: " + e;
        } finally {
            if (dump != null) {
                try {
                    dump.close();
                    log.info("采集产物已关闭: " + dumpFile);
                } catch (IOException e) {
                    log.warn("关闭采集文件失败: " + e);
                }
            }
            if (codec != null) {
                try {
                    codec.stop();
                } catch (Exception e) {
                    log.warn("组件停止时报错: " + e);
                }
                try {
                    codec.release();
                } catch (Exception e) {
                    log.warn("组件释放时报错: " + e);
                }
            }
            if (extractor != null) {
                extractor.release();
            }
            if (source != null) {
                try {
                    source.close();
                } catch (IOException ignored) {
                }
            }
            if (stats != null) {
                // 补一次最终读数，界面才不会停在最后一个快照上
                stats.window(System.nanoTime());
                final String text = stats.text(paused);
                final long positionUs = stats.lastPtsUs;
                final long totalUs = stats.durationUs;
                ui.post(() -> {
                    listener.onStats(text);
                    listener.onPosition(positionUs, totalUs);
                });
            }
            runningThread = null;
            final String done = reason;
            ui.post(() -> listener.onFinished(done));
        }
    }

    private void decodeLoop(MediaCodec codec, MediaExtractor extractor, SessionStats stats,
                            FileOutputStream dump, int sampleBytes) {
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        ByteBuffer sampleBuffer = ByteBuffer.allocateDirect(sampleBytes);
        long ptsBaseUs = -1;
        long paceBaseNanos = 0;
        long lastOutputNanos = System.nanoTime();
        long lastStatsNanos = System.nanoTime();
        long lastStallWarnNanos = 0;
        long submitted = 0;
        long received = 0;
        boolean inputEos = false;
        boolean warnedNoImage = false;

        while (!stopRequested) {
            if (seekUs >= 0) {
                long target = seekUs;
                seekUs = -1;
                extractor.seekTo(target, MediaExtractor.SEEK_TO_PREVIOUS_SYNC);
                try {
                    codec.flush();
                } catch (IllegalStateException e) {
                    log.warn("flush 失败: " + e);
                }
                synchronized (renderQueue) {
                    renderQueue.clear();
                }
                submitNanos.clear();
                submitted = 0;
                received = 0;
                inputEos = false;
                ptsBaseUs = -1;
                reanchor = true;
                stats.onSeek();
                log.info("跳转到 " + (target / 1000) + " ms，定位到 "
                        + (Math.max(0, extractor.getSampleTime()) / 1000) + " ms");
            }

            if (reanchor && !paused) {
                ptsBaseUs = -1;
                reanchor = false;
            }

            long inflight = submitted - received;
            boolean feeding = !inputEos && !paused && inflight < MAX_INFLIGHT;
            if (feeding) {
                int inIndex = codec.dequeueInputBuffer(0);
                if (inIndex >= 0) {
                    // 先读进自己的缓冲区：直接读进组件输入缓冲时，样本超过容量会让
                    // libstagefright 的 MediaBuffer::set_range 断言，进程以 SIGABRT 终止
                    sampleBuffer.clear();
                    int size = extractor.readSampleData(sampleBuffer, 0);
                    if (size < 0) {
                        codec.queueInputBuffer(inIndex, 0, 0, 0,
                                MediaCodec.BUFFER_FLAG_END_OF_STREAM);
                        inputEos = true;
                        stats.markInputEos();
                        log.info("输入队列结束：已送 EOS，等待输出排空");
                    } else {
                        ByteBuffer input = codec.getInputBuffer(inIndex);
                        if (input == null) {
                            log.error("解封装给出样本，但组件没有输入缓冲可用");
                            break;
                        }
                        if (size > input.capacity()) {
                            log.error(String.format(Locale.US,
                                    "样本 %dB 超出组件输入缓冲 %dB", size, input.capacity()));
                            codec.queueInputBuffer(inIndex, 0, 0, 0,
                                    MediaCodec.BUFFER_FLAG_END_OF_STREAM);
                            break;
                        }
                        long ptsUs = extractor.getSampleTime();
                        int sampleFlags = extractor.getSampleFlags();
                        boolean key = (sampleFlags & MediaExtractor.SAMPLE_FLAG_SYNC) != 0;
                        sampleBuffer.limit(size);
                        sampleBuffer.position(0);
                        input.clear();
                        input.put(sampleBuffer);
                        codec.queueInputBuffer(inIndex, 0, size, ptsUs,
                                key ? MediaCodec.BUFFER_FLAG_KEY_FRAME : 0);
                        submitNanos.put(ptsUs, System.nanoTime());
                        stats.onInput(ptsUs, size, key);
                        submitted++;
                        if (verbose) {
                            log.info(String.format(Locale.US, "送入 #%d pts=%dms %dB%s",
                                    stats.inFrames, ptsUs / 1000, size, key ? " 关键帧" : ""));
                        }
                        extractor.advance();
                    }
                }
            }

            int outIndex = codec.dequeueOutputBuffer(info, DEQUEUE_TIMEOUT_US);
            if (outIndex == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                MediaFormat output = codec.getOutputFormat();
                log.info("输出格式变化:\n" + FormatDump.describe(output));
                ui.post(() -> listener.onOutputFormat(output));
            } else if (outIndex == MediaCodec.INFO_TRY_AGAIN_LATER) {
            } else if (outIndex >= 0) {
                received++;
                boolean config = (info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0;
                boolean eos = (info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0;
                Long submittedAt = submitNanos.remove(info.presentationTimeUs);
                double decodeMs = submittedAt == null
                        ? 0 : (System.nanoTime() - submittedAt) / 1e6;
                if (!config) {
                    stats.onOutput(info.presentationTimeUs, decodeMs,
                            (info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0);
                }

                boolean render = surface == null || (!paused) || stepBudget > 0;
                if (surface != null && render) {
                    if (stepBudget > 0) {
                        stepBudget--;
                    }
                    if (ptsBaseUs < 0) {
                        ptsBaseUs = info.presentationTimeUs;
                        paceBaseNanos = System.nanoTime();
                        log.info("定速基准 pts=" + (info.presentationTimeUs / 1000) + " ms，速度 "
                                + speed);
                    }
                    long targetNanos = paceBaseNanos
                            + (long) ((info.presentationTimeUs - ptsBaseUs) * 1000.0 / speed);
                    sleepUntil(targetNanos);
                    // OnFrameRendered 回报的是 BOOTTIME（含休眠），用 elapsedRealtimeNanos 对齐
                    long releaseNanos = SystemClock.elapsedRealtimeNanos();
                    synchronized (renderQueue) {
                        renderQueue.addLast(new long[]{info.presentationTimeUs, releaseNanos});
                    }
                    if (!release(codec, outIndex, true)) {
                        break;
                    }
                    stats.onRendered();
                    if (verbose) {
                        log.info(String.format(Locale.US,
                                "解出 #%d pts=%dms 解码=%.2fms 定速=%.2fms",
                                stats.outFrames, info.presentationTimeUs / 1000, decodeMs,
                                (releaseNanos - targetNanos) / 1e6));
                    }
                } else if (surface != null) {
                    if (!release(codec, outIndex, false)) {
                        break;
                    }
                    stats.dropped++;
                } else {
                    if (!warnedNoImage && writeY(codec, outIndex, info, dump, stats)) {
                        warnedNoImage = true;
                    }
                    if (!release(codec, outIndex, false)) {
                        break;
                    }
                }
                lastOutputNanos = System.nanoTime();

                if (eos) {
                    log.info("收到输出 EOS（LAST），本轮送入 " + stats.inFrames
                            + " 帧，解出 " + stats.outFrames + " 帧");
                    if (!loop) {
                        break;
                    }
                    extractor.seekTo(0, MediaExtractor.SEEK_TO_CLOSEST_SYNC);
                    codec.flush();
                    synchronized (renderQueue) {
                        renderQueue.clear();
                    }
                    submitNanos.clear();
                    submitted = 0;
                    received = 0;
                    inputEos = false;
                    ptsBaseUs = -1;
                    stats.onLoop();
                    log.info("循环第 " + stats.loops + " 轮");
                }
            }

            long now = System.nanoTime();
            if (!paused && !stopRequested && now - lastOutputNanos > STALL_WARN_MS * 1_000_000L
                    && now - lastStallWarnNanos > STALL_WARN_MS * 1_000_000L
                    && (stats.inFrames > 0 || stats.inputEos)) {
                lastStallWarnNanos = now;
                log.warn(String.format(Locale.US,
                        "输出停滞 %.1fs：送入 %d，解出 %d，渲染 %d，在飞 %d%s",
                        (now - lastOutputNanos) / 1e9, stats.inFrames, stats.outFrames,
                        stats.rendered, inflight, stats.inputEos ? "，输入已 EOS" : ""));
            }

            if (now - lastStatsNanos > STATS_PERIOD_MS * 1_000_000L) {
                lastStatsNanos = now;
                stats.window(now);
                final String text = stats.text(paused);
                final long positionUs = stats.lastPtsUs;
                final long totalUs = stats.durationUs;
                ui.post(() -> {
                    listener.onStats(text);
                    listener.onPosition(positionUs, totalUs);
                });
            }
        }
        stats.window(System.nanoTime());
    }

    private void sleepUntil(long targetNanos) {
        while (!stopRequested) {
            long remaining = (targetNanos - System.nanoTime()) / 1_000_000L;
            if (remaining <= 0) {
                return;
            }
            try {
                Thread.sleep(Math.min(remaining, 5));
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                return;
            }
        }
    }

    private void onFrameRendered(MediaCodec codec, long presentationTimeUs, long nanoTime) {
        long[] head;
        synchronized (renderQueue) {
            head = renderQueue.pollFirst();
        }
        if (head == null || stats == null) {
            return;
        }
        if (presentClockOffset == Long.MIN_VALUE) {
            presentClockOffset = SystemClock.elapsedRealtimeNanos() - nanoTime;
        }
        double lagMs = (nanoTime + presentClockOffset - head[1]) / 1e6;
        stats.onPresent(lagMs);
    }

    /** 组件进错误态后释放会抛异常，记下后结束循环。 */
    private boolean release(MediaCodec codec, int index, boolean render) {
        try {
            codec.releaseOutputBuffer(index, render);
            return true;
        } catch (IllegalStateException e) {
            log.error("释放输出缓冲失败，组件已进入错误态: " + e);
            return false;
        }
    }

    @Override
    public boolean stopRequested() {
        return stopRequested;
    }

    @Override
    public long takeSeekUs() {
        long target = seekUs;
        seekUs = -1;
        return target;
    }

    @Override
    public boolean takeStep() {
        if (stepBudget > 0) {
            stepBudget--;
            return true;
        }
        return false;
    }

    /** 返回 true 表示组件给的 Image 为空，界面层只提示一次。 */
    private boolean writeY(MediaCodec codec, int index, MediaCodec.BufferInfo info,
                           FileOutputStream dump, SessionStats stats) {
        if (dump == null) {
            return true;
        }
        Image image = codec.getOutputImage(index);
        if (image == null) {
            log.warn("采集模式拿不到输出 Image，组件可能只提供 ByteBuffer");
            return true;
        }
        try {
            Rect crop = image.getCropRect();
            Image.Plane plane = image.getPlanes()[0];
            ByteBuffer buffer = plane.getBuffer();
            int rowStride = plane.getRowStride();
            byte[] row = new byte[crop.width()];
            for (int y = 0; y < crop.height(); y++) {
                int offset = (crop.top + y) * rowStride + crop.left * plane.getPixelStride();
                if (offset + crop.width() > buffer.limit()) {
                    break;
                }
                buffer.position(offset);
                buffer.get(row, 0, crop.width());
                dump.write(row);
            }
            stats.captured++;
            if (verbose) {
                log.info("采集 #" + stats.captured + " pts=" + (info.presentationTimeUs / 1000)
                        + "ms " + crop.width() + "x" + crop.height() + " stride=" + rowStride);
            }
        } catch (IOException e) {
            log.error("写采集文件失败: " + e);
            return true;
        } finally {
            image.close();
        }
        return false;
    }
}
