// SPDX-License-Identifier: GPL-3.0-or-later
package dev.strayloaf.videoprobe;

import android.media.MediaFormat;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/** MediaFormat 的展开：逐字段打印，并解析 csd-0/csd-1 里的 NAL 类型与长度。 */
final class FormatDump {

    private FormatDump() {
    }

    static String oneLine(MediaFormat format) {
        String mime = str(format, MediaFormat.KEY_MIME, "?");
        StringBuilder text = new StringBuilder(mime);
        if (format.containsKey(MediaFormat.KEY_WIDTH)) {
            text.append(' ').append(value(format, MediaFormat.KEY_WIDTH))
                    .append('x').append(value(format, MediaFormat.KEY_HEIGHT));
        }
        if (format.containsKey(MediaFormat.KEY_FRAME_RATE)) {
            text.append(' ').append(value(format, MediaFormat.KEY_FRAME_RATE)).append("fps");
        }
        if (format.containsKey(MediaFormat.KEY_BIT_RATE)) {
            double bitrate = number(format, MediaFormat.KEY_BIT_RATE, 0);
            text.append(' ').append(Math.round(bitrate / 1000)).append("kbps");
        }
        return text.toString();
    }

    /** 同一字段在不同容器里可能是 Integer、Long 或 Float。 */
    static double number(MediaFormat format, String key, double fallback) {
        if (!format.containsKey(key)) {
            return fallback;
        }
        try {
            return Double.parseDouble(value(format, key));
        } catch (NumberFormatException e) {
            return fallback;
        }
    }

    static String describe(MediaFormat format) {
        StringBuilder text = new StringBuilder();
        text.append("  原始: ").append(format).append('\n');
        append(text, format, MediaFormat.KEY_MIME, "mime");
        append(text, format, MediaFormat.KEY_WIDTH, "width");
        append(text, format, MediaFormat.KEY_HEIGHT, "height");
        append(text, format, MediaFormat.KEY_FRAME_RATE, "frame-rate");
        append(text, format, MediaFormat.KEY_BIT_RATE, "bitrate");
        append(text, format, MediaFormat.KEY_MAX_INPUT_SIZE, "max-input-size");
        append(text, format, "rotation-degrees", "rotation");
        append(text, format, "stride", "stride");
        append(text, format, "slice-height", "slice-height");
        append(text, format, MediaFormat.KEY_COLOR_FORMAT, "color-format");
        append(text, format, MediaFormat.KEY_PROFILE, "profile");
        append(text, format, MediaFormat.KEY_LEVEL, "level");
        append(text, format, MediaFormat.KEY_DURATION, "duration");
        append(text, format, "display-width", "display-width");
        append(text, format, "display-height", "display-height");
        for (String key : new String[]{"csd-0", "csd-1", "csd-2"}) {
            if (!format.containsKey(key)) {
                continue;
            }
            ByteBuffer buffer = format.getByteBuffer(key);
            if (buffer == null) {
                continue;
            }
            text.append("  ").append(key).append(": ")
                    .append(describeCsd(buffer.duplicate())).append('\n');
        }
        return text.toString().trim();
    }

    /** csd-0 在 H.264 与 HEVC 里都是 Annex-B 的 SPS 与 PPS，可与固件的解析失败日志对照。 */
    static String describeCsd(ByteBuffer buffer) {
        buffer.order(ByteOrder.BIG_ENDIAN);
        int total = buffer.remaining();
        List<String> nals = new ArrayList<>();
        byte[] bytes = new byte[Math.min(total, 4096)];
        buffer.duplicate().get(bytes, 0, bytes.length);
        // 只在 4 字节起始码的第三、四位上找 00 00 01，3 字节起始码同样命中
        int offset = 0;
        while (offset + 3 < bytes.length) {
            if (bytes[offset] != 0 || bytes[offset + 1] != 0
                    || bytes[offset + 2] != 1) {
                offset++;
                continue;
            }
            int start = offset + 3;
            int next = findStartCode(bytes, start);
            int end = next < 0 ? bytes.length : next;
            nals.add("nal" + (bytes[start] & 0x1F) + "(" + (end - start) + "B@" + start + ")");
            offset = end;
        }
        if (nals.isEmpty()) {
            return total + "B " + hex(bytes, Math.min(24, bytes.length));
        }
        return total + "B " + String.join(" ", nals) + " " + hex(bytes, Math.min(12, bytes.length));
    }

    static String hex(byte[] bytes, int count) {
        StringBuilder text = new StringBuilder();
        for (int i = 0; i < count && i < bytes.length; i++) {
            text.append(String.format(Locale.US, "%02x", bytes[i]));
        }
        if (count < bytes.length) {
            text.append("..");
        }
        return text.toString();
    }

    private static int findStartCode(byte[] bytes, int from) {
        for (int i = from; i + 3 < bytes.length; i++) {
            if (bytes[i] == 0 && bytes[i + 1] == 0
                    && (bytes[i + 2] == 1 || (bytes[i + 2] == 0 && bytes[i + 3] == 1))) {
                return i;
            }
        }
        return -1;
    }

    private static void append(StringBuilder text, MediaFormat format, String key, String label) {
        if (!format.containsKey(key)) {
            return;
        }
        text.append("  ").append(label).append(" = ").append(value(format, key)).append('\n');
    }

    static String value(MediaFormat format, String key) {
        try {
            return String.valueOf(format.getInteger(key));
        } catch (ClassCastException ignored) {
        }
        try {
            return String.valueOf(format.getLong(key));
        } catch (ClassCastException ignored) {
        }
        try {
            return String.valueOf(format.getFloat(key));
        } catch (ClassCastException ignored) {
        }
        try {
            return String.valueOf(format.getString(key));
        } catch (ClassCastException ignored) {
            return "?";
        }
    }

    private static String str(MediaFormat format, String key, String fallback) {
        if (!format.containsKey(key)) {
            return fallback;
        }
        String value = format.getString(key);
        return value == null ? fallback : value;
    }
}
