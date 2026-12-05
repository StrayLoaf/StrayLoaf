// SPDX-License-Identifier: GPL-3.0-or-later
package dev.strayloaf.videoprobe;

import java.text.SimpleDateFormat;
import java.util.ArrayDeque;
import java.util.Date;
import java.util.Locale;

/** 进程内的环形日志，同时把每一行转发给 logcat（标记 VideoProbe）。 */
final class ProbeLog {

    private static final String TAG = "VideoProbe";
    private static final int CAPACITY = 800;

    interface Sink {
        void onLine(String line);
    }

    private final ArrayDeque<String> lines = new ArrayDeque<>(CAPACITY);
    private final SimpleDateFormat clock = new SimpleDateFormat("HH:mm:ss.SSS", Locale.US);

    private Sink sink;

    void setSink(Sink sink) {
        this.sink = sink;
    }

    void info(String message) {
        add("I", message);
    }

    void warn(String message) {
        add("W", message);
    }

    void error(String message) {
        add("E", message);
    }

    String snapshot() {
        StringBuilder text = new StringBuilder();
        synchronized (lines) {
            for (String line : lines) {
                text.append(line).append('\n');
            }
        }
        return text.toString();
    }

    void clear() {
        synchronized (lines) {
            lines.clear();
        }
    }

    private void add(String level, String message) {
        String line = clock.format(new Date()) + " " + level + " " + message;
        synchronized (lines) {
            if (lines.size() == CAPACITY) {
                lines.removeFirst();
            }
            lines.addLast(line);
        }
        int priority = level.equals("E") ? 6 : level.equals("W") ? 5 : 4;
        android.util.Log.println(priority, TAG, message);
        Sink target = sink;
        if (target != null) {
            target.onLine(line);
        }
    }
}
