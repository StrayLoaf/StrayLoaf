// SPDX-License-Identifier: GPL-3.0-or-later
package dev.strayloaf.videoprobe;

import java.util.Locale;

/** 会话读数：硬解与软解共用同一份计数，text() 生成界面上的读数块。 */
final class SessionStats {

    final String engine;
    final int width;
    final int height;
    final long durationUs;
    final float nominalFps;
    final boolean surfaceMode;

    long inFrames;
    long outFrames;
    long rendered;
    long dropped;
    long keyFrames;
    long bytesIn;
    long captured;
    long loops;
    boolean inputEos;
    boolean outputEos;

    double decodeSumMs;
    double decodeMaxMs;
    long lastPtsUs;
    long firstPtsUs = -1;

    private long presentCount;
    private double presentSumMs;
    private double presentMaxMs;

    private long windowStartNanos = System.nanoTime();
    private long windowFrames;
    private double windowFps;

    SessionStats(String engine, int width, int height, long durationUs, float nominalFps,
                 boolean surfaceMode) {
        this.engine = engine;
        this.width = width;
        this.height = height;
        this.durationUs = durationUs;
        this.nominalFps = nominalFps;
        this.surfaceMode = surfaceMode;
    }

    void onInput(long ptsUs, int size, boolean key) {
        inFrames++;
        bytesIn += size;
        if (key) {
            keyFrames++;
        }
        if (firstPtsUs < 0) {
            firstPtsUs = ptsUs;
        }
    }

    void onOutput(long ptsUs, double decodeMs, boolean eos) {
        outFrames++;
        decodeSumMs += decodeMs;
        decodeMaxMs = Math.max(decodeMaxMs, decodeMs);
        lastPtsUs = ptsUs;
        if (eos) {
            outputEos = true;
        }
    }

    void onRendered() {
        rendered++;
        windowFrames++;
    }

    void onSoftFrame(long ptsUs, double decodeMs, double presentMs, long packets, long bytes,
                     long keys) {
        inFrames = packets;
        bytesIn = bytes;
        keyFrames = keys;
        outFrames++;
        rendered++;
        windowFrames++;
        decodeSumMs += decodeMs;
        decodeMaxMs = Math.max(decodeMaxMs, decodeMs);
        lastPtsUs = ptsUs;
        onPresent(presentMs);
    }

    synchronized void onPresent(double milliseconds) {
        presentCount++;
        presentSumMs += milliseconds;
        presentMaxMs = Math.max(presentMaxMs, milliseconds);
    }

    void onSeek() {
        firstPtsUs = -1;
    }

    void onLoop() {
        loops++;
    }

    void markInputEos() {
        inputEos = true;
    }

    void window(long nowNanos) {
        long elapsed = nowNanos - windowStartNanos;
        if (elapsed >= 1_000_000_000L) {
            windowFps = windowFrames * 1e9 / elapsed;
            windowStartNanos = nowNanos;
            windowFrames = 0;
        }
    }

    synchronized String text(boolean paused) {
        StringBuilder text = new StringBuilder();
        text.append(engine).append("  ").append(width).append('x').append(height)
                .append(surfaceMode ? "  Surface" : "  Y 平面采集").append('\n');
        text.append(String.format(Locale.US, "送入 %d · 解出 %d · 渲染 %d · 丢弃 %d · 关键帧 %d",
                inFrames, outFrames, rendered, dropped, keyFrames));
        if (captured > 0) {
            text.append(" · 采集 ").append(captured);
        }
        text.append('\n');
        double mbps = 0;
        long spanUs = lastPtsUs - firstPtsUs;
        if (spanUs > 0) {
            mbps = bytesIn * 8.0 / (spanUs / 1e6) / 1e6;
        }
        text.append(String.format(Locale.US, "输出 %.1ffps · %.2fMbps · 解码 %.2f/%.2fms",
                windowFps, mbps, outFrames == 0 ? 0 : decodeSumMs / outFrames, decodeMaxMs));
        if (presentCount > 0) {
            text.append(String.format(Locale.US, " · 呈现 %.2f/%.2fms",
                    presentSumMs / presentCount, presentMaxMs));
        }
        text.append('\n');
        text.append(String.format(Locale.US, "位置 %.2fs / %.2fs · 循环 %d%s%s",
                lastPtsUs / 1e6, durationUs / 1e6, loops,
                inputEos ? " · 输入 EOS" : "", outputEos ? " · 输出 EOS" : ""));
        if (paused) {
            text.append(" · 暂停");
        }
        return text.toString();
    }
}
