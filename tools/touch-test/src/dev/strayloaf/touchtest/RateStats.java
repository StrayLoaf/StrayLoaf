package dev.strayloaf.touchtest;

import android.os.SystemClock;

import java.util.ArrayDeque;

final class RateStats {

    private static final long WINDOW_US = 1_000_000L;
    private static final long GAP_US = 150_000L;
    private static final int MAX_WINDOW = 4096;

    private final ArrayDeque<Long> sampleWindow = new ArrayDeque<>();
    private final ArrayDeque<Long> frameWindow = new ArrayDeque<>();

    private long lastFrameUs = -1;
    private long lastSampleUs = -1;

    private long sampleCount;
    private long frameCount;
    private long multiFrameCount;

    private long minDtUs = Long.MAX_VALUE;
    private long maxDtUs = Long.MIN_VALUE;
    private double sumDtUs;
    private long dtCount;

    private double mergeEma = 1.0;
    private int lastHistorySize;

    void onFrame(long[] times, int pointers) {
        if (times == null || times.length == 0) {
            return;
        }
        int n = times.length;
        long last = times[n - 1];
        lastHistorySize = n - 1;

        frameCount++;
        if (n > 1) {
            multiFrameCount++;
        }
        mergeEma = mergeEma * 0.95 + n * 0.05;

        if (lastFrameUs >= 0) {
            long dt = last - lastFrameUs;
            if (dt > 0 && dt < GAP_US) {
                push(frameWindow, last);
            }
        }
        lastFrameUs = last;

        long prev = lastSampleUs;
        for (int i = 0; i < n; i++) {
            long t = times[i];
            if (prev >= 0) {
                long dt = t - prev;
                if (dt > 0 && dt < GAP_US) {
                    sampleCount++;
                    dtCount++;
                    sumDtUs += dt;
                    if (dt < minDtUs) {
                        minDtUs = dt;
                    }
                    if (dt > maxDtUs) {
                        maxDtUs = dt;
                    }
                }
            }
            prev = t;
            push(sampleWindow, t);
        }
        lastSampleUs = last;

        prune(SystemClock.uptimeMillis() * 1000L);
    }

    private static void push(ArrayDeque<Long> q, long t) {
        q.addLast(t);
        while (q.size() > MAX_WINDOW) {
            q.pollFirst();
        }
    }

    void prune(long nowUs) {
        pruneQueue(sampleWindow, nowUs);
        pruneQueue(frameWindow, nowUs);
    }

    private static void pruneQueue(ArrayDeque<Long> q, long nowUs) {
        long cutoff = nowUs - WINDOW_US;
        while (!q.isEmpty() && q.peekFirst() < cutoff) {
            q.pollFirst();
        }
    }

    private static double hz(ArrayDeque<Long> q) {
        if (q.size() < 2) {
            return 0.0;
        }
        long span = q.peekLast() - q.peekFirst();
        if (span <= 0) {
            return 0.0;
        }
        return (q.size() - 1) * 1_000_000.0 / span;
    }

    double sampleHz() {
        return hz(sampleWindow);
    }

    double frameHz() {
        return hz(frameWindow);
    }

    long sampleCount() {
        return sampleCount;
    }

    long frameCount() {
        return frameCount;
    }

    long multiFrameCount() {
        return multiFrameCount;
    }

    int lastHistorySize() {
        return lastHistorySize;
    }

    double mergeAverage() {
        return mergeEma;
    }

    double avgDtUs() {
        return dtCount == 0 ? 0 : sumDtUs / dtCount;
    }

    long minDtUs() {
        return minDtUs == Long.MAX_VALUE ? 0 : minDtUs;
    }

    long maxDtUs() {
        return maxDtUs == Long.MIN_VALUE ? 0 : maxDtUs;
    }

    void reset() {
        sampleWindow.clear();
        frameWindow.clear();
        lastFrameUs = -1;
        lastSampleUs = -1;
        sampleCount = 0;
        frameCount = 0;
        multiFrameCount = 0;
        minDtUs = Long.MAX_VALUE;
        maxDtUs = Long.MIN_VALUE;
        sumDtUs = 0;
        dtCount = 0;
        mergeEma = 1.0;
        lastHistorySize = 0;
    }
}
