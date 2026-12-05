// SPDX-License-Identifier: GPL-3.0-or-later
package dev.strayloaf.videoprobe;

import android.view.Surface;

/** 软解路径的 JNI 入口：native 侧解封装、解码，并把 RGBA 帧贴上 Surface。 */
final class SoftDecoder {

    /** 由 {@link SoftPlayback} 实现；方法名与签名被 native 侧按字符串解析。 */
    interface Sink {
        void onStreamInfo(int width, int height, long durationUs, float frameRate,
                          String codecName);

        void onInfo(String line);

        void onFrame(long ptsUs, double decodeMs, double presentMs, long packets, long bytes,
                     long keyFrames);

        boolean shouldStop();

        boolean isPaused();

        long takeSeekUs();

        boolean takeStep();
    }

    private SoftDecoder() {
    }

    static native String version();

    static native int run(String path, Surface surface, Sink sink, float speed, boolean loop);

    static {
        System.loadLibrary("videoprobe_soft");
    }
}
