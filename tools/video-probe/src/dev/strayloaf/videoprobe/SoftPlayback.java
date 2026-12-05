// SPDX-License-Identifier: GPL-3.0-or-later
package dev.strayloaf.videoprobe;

import android.content.ContentResolver;
import android.content.res.AssetFileDescriptor;
import android.net.Uri;
import android.os.Handler;
import android.view.Surface;

import java.io.IOException;

/** 软解会话：把 Uri 变成 ffmpeg 能打开的路径，并把 native 的读数转给界面。 */
final class SoftPlayback implements SoftDecoder.Sink {

    interface Controls {
        boolean stopRequested();

        boolean isPaused();

        long takeSeekUs();

        boolean takeStep();
    }

    private static final long STATS_PERIOD_MS = 250;

    private final ContentResolver resolver;
    private final ProbeLog log;
    private final VideoPlayer.Listener listener;
    private final Handler ui;
    private final Controls controls;
    private final Uri uri;
    private final Surface surface;
    private final float speed;
    private final boolean loop;

    private SessionStats stats;
    private long lastStatsNanos = System.nanoTime();

    SoftPlayback(ContentResolver resolver, ProbeLog log, VideoPlayer.Listener listener, Handler ui,
                 Controls controls, Uri uri, Surface surface, float speed, boolean loop) {
        this.resolver = resolver;
        this.log = log;
        this.listener = listener;
        this.ui = ui;
        this.controls = controls;
        this.uri = uri;
        this.surface = surface;
        this.speed = speed;
        this.loop = loop;
    }

    void run() {
        if (surface == null) {
            log.error("软解要往 Surface 贴图，Y 平面采集模式只能用硬解路径");
            return;
        }
        String path = null;
        AssetFileDescriptor holder = null;
        try {
            if ("file".equals(uri.getScheme())) {
                path = uri.getPath();
            } else {
                holder = resolver.openAssetFileDescriptor(uri, "r");
                if (holder == null) {
                    throw new IOException("无法打开 " + uri);
                }
                path = "/proc/self/fd/" + holder.getParcelFileDescriptor().getFd();
                if (holder.getStartOffset() != 0) {
                    log.warn("该来源带着起始偏移 " + holder.getStartOffset()
                            + " 字节，ffmpeg 按整文件读取，时间轴可能偏移");
                }
            }
            log.info("软解路径 " + path);
            int rc = SoftDecoder.run(path, surface, this, speed, loop);
            if (rc != 0) {
                log.error("软解返回 " + rc);
            }
            publishStats();
        } catch (IOException e) {
            log.error("软解打开文件失败: " + e);
        } finally {
            if (holder != null) {
                try {
                    holder.close();
                } catch (IOException ignored) {
                }
            }
        }
    }

    @Override
    public void onStreamInfo(int width, int height, long durationUs, float frameRate,
                             String codecName) {
        stats = new SessionStats("软解 " + codecName, width, height, durationUs, frameRate, true);
        ui.post(() -> listener.onTrack(codecName, "软解 " + codecName, width, height, durationUs));
    }

    @Override
    public void onInfo(String line) {
        log.info(line);
    }

    @Override
    public void onFrame(long ptsUs, double decodeMs, double presentMs, long packets, long bytes,
                        long keyFrames) {
        if (stats == null) {
            return;
        }
        stats.onSoftFrame(ptsUs, decodeMs, presentMs, packets, bytes, keyFrames);
        long now = System.nanoTime();
        if (now - lastStatsNanos < STATS_PERIOD_MS * 1_000_000L) {
            return;
        }
        lastStatsNanos = now;
        stats.window(now);
        final String text = stats.text(controls.isPaused());
        final long positionUs = ptsUs;
        final long totalUs = stats.durationUs;
        ui.post(() -> {
            listener.onStats(text);
            listener.onPosition(positionUs, totalUs);
        });
    }

    @Override
    public boolean shouldStop() {
        return controls.stopRequested();
    }

    private void publishStats() {
        if (stats == null) {
            return;
        }
        stats.window(System.nanoTime());
        final String text = stats.text(controls.isPaused());
        final long positionUs = stats.lastPtsUs;
        final long totalUs = stats.durationUs;
        ui.post(() -> {
            listener.onStats(text);
            listener.onPosition(positionUs, totalUs);
        });
    }

    @Override
    public boolean isPaused() {
        return controls.isPaused();
    }

    @Override
    public long takeSeekUs() {
        return controls.takeSeekUs();
    }

    @Override
    public boolean takeStep() {
        return controls.takeStep();
    }
}
