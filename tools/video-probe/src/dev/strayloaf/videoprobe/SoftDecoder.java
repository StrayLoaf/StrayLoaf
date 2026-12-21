// SPDX-License-Identifier: GPL-3.0-or-later
package dev.strayloaf.videoprobe;

import android.view.Surface;

final class SoftDecoder {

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
