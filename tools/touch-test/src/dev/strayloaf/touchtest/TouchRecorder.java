package dev.strayloaf.touchtest;

import android.content.Context;
import android.os.Build;
import android.view.MotionEvent;

import java.io.BufferedWriter;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.OutputStreamWriter;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.List;
import java.util.Locale;

final class TouchRecorder {

    private static final String COLUMNS =
            "t_us,recv_us,action,device,source,pointer,pointers,history_size,frame_dt_us,"
                    + "hist_dt_us,raw_x,raw_y,view_x,view_y,pressure,size,touch_major,touch_minor,"
                    + "tool_major,tool_minor,orientation,tilt,tool_type,sample";

    private BufferedWriter writer;
    private File file;
    private long rows;
    private long sinceFlush;
    private final StringBuilder line = new StringBuilder(512);
    private final StringBuilder hist = new StringBuilder(256);

    boolean isRecording() {
        return writer != null;
    }

    long rows() {
        return rows;
    }

    File file() {
        return file;
    }

    File start(Context context, List<TouchDevices.Info> devices, int width, int height, float density) {
        stop();
        File dir = new File(context.getExternalFilesDir(null), "logs");
        if (!dir.exists() && !dir.mkdirs()) {
            return null;
        }
        String stamp = new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(new Date());
        file = new File(dir, "touch-" + stamp + ".csv");
        try {
            writer = new BufferedWriter(
                    new OutputStreamWriter(new FileOutputStream(file), StandardCharsets.UTF_8),
                    64 * 1024);
            rows = 0;
            sinceFlush = 0;
            StringBuilder head = new StringBuilder(512);
            head.append("# touch-test CSV v1\n");
            head.append("# started ").append(new SimpleDateFormat("yyyy-MM-dd HH:mm:ss.SSS", Locale.US)
                    .format(new Date())).append('\n');
            head.append("# build ").append(Build.FINGERPRINT).append('\n');
            head.append("# display ").append(width).append('x').append(height)
                    .append(" density ").append(density).append('\n');
            for (TouchDevices.Info d : devices) {
                head.append("# device ").append(d.id).append(' ').append(d.name)
                        .append(' ').append(d.source).append(' ').append(d.axes).append('\n');
            }
            head.append("# columns ").append(COLUMNS).append('\n');
            writer.write(head.toString());
            return file;
        } catch (IOException e) {
            closeQuietly();
            file = null;
            return null;
        }
    }

    void onEvent(MotionEvent ev, long recvUs, long[] times, long frameDt,
                 int locX, int locY) {
        if (writer == null) {
            return;
        }
        int pointers = ev.getPointerCount();
        int historySize = ev.getHistorySize();
        int action = ev.getActionMasked();
        int deviceId = ev.getDeviceId();
        int source = ev.getSource();
        int samples = historySize + 1;

        hist.setLength(0);
        for (int i = 1; i < times.length; i++) {
            if (i > 1) {
                hist.append('|');
            }
            hist.append(times[i] - times[i - 1]);
        }

        try {
            for (int s = 0; s < samples; s++) {
                boolean current = s == historySize;
                long sampleUs = times[s];
                for (int i = 0; i < pointers; i++) {
                    line.setLength(0);
                    line.append(sampleUs).append(',')
                            .append(recvUs).append(',')
                            .append(action).append(',')
                            .append(deviceId).append(',')
                            .append(source).append(',')
                            .append(i).append(',')
                            .append(pointers).append(',')
                            .append(historySize).append(',')
                            .append(frameDt).append(',');
                    if (i == 0 && s == 0) {
                        line.append(hist);
                    }
                    float x = current ? ev.getX(i) : ev.getHistoricalX(i, s);
                    float y = current ? ev.getY(i) : ev.getHistoricalY(i, s);
                    float rawX = current ? rawX(ev, i, locX) : x + locX;
                    float rawY = current ? rawY(ev, i, locY) : y + locY;
                    float pressure = current ? ev.getPressure(i) : ev.getHistoricalPressure(i, s);
                    float size = current ? ev.getSize(i) : ev.getHistoricalSize(i, s);
                    float touchMajor = current ? ev.getTouchMajor(i) : ev.getHistoricalTouchMajor(i, s);
                    float touchMinor = current ? ev.getTouchMinor(i) : ev.getHistoricalTouchMinor(i, s);
                    float toolMajor = current ? ev.getToolMajor(i) : ev.getHistoricalToolMajor(i, s);
                    float toolMinor = current ? ev.getToolMinor(i) : ev.getHistoricalToolMinor(i, s);
                    float orientation = current ? ev.getOrientation(i) : ev.getHistoricalOrientation(i, s);
                    float tilt = current ? axis(ev, MotionEvent.AXIS_TILT, i)
                            : historicalAxis(ev, MotionEvent.AXIS_TILT, i, s);
                    line.append(',');
                    appendFloat(line, rawX, 2);
                    line.append(',');
                    appendFloat(line, rawY, 2);
                    line.append(',');
                    appendFloat(line, x, 2);
                    line.append(',');
                    appendFloat(line, y, 2);
                    line.append(',');
                    appendFloat(line, pressure, 4);
                    line.append(',');
                    appendFloat(line, size, 4);
                    line.append(',');
                    appendFloat(line, touchMajor, 2);
                    line.append(',');
                    appendFloat(line, touchMinor, 2);
                    line.append(',');
                    appendFloat(line, toolMajor, 2);
                    line.append(',');
                    appendFloat(line, toolMinor, 2);
                    line.append(',');
                    appendFloat(line, orientation, 4);
                    line.append(',');
                    appendFloat(line, tilt, 4);
                    line.append(',');
                    line.append(ev.getToolType(i));
                    line.append(',');
                    line.append(s);
                    line.append('\n');
                    writer.write(line.toString());
                    rows++;
                }
            }
            sinceFlush += pointers;
            if (sinceFlush >= 256) {
                writer.flush();
                sinceFlush = 0;
            }
        } catch (IOException e) {
            stop();
        }
    }

    private static float rawX(MotionEvent ev, int pointer, int locX) {
        if (Build.VERSION.SDK_INT >= 29) {
            return ev.getRawX(pointer);
        }
        return ev.getX(pointer) + locX;
    }

    private static float rawY(MotionEvent ev, int pointer, int locY) {
        if (Build.VERSION.SDK_INT >= 29) {
            return ev.getRawY(pointer);
        }
        return ev.getY(pointer) + locY;
    }

    private static float axis(MotionEvent ev, int axis, int pointer) {
        if (Build.VERSION.SDK_INT >= 29) {
            return ev.getAxisValue(axis, pointer);
        }
        return 0f;
    }

    private static float historicalAxis(MotionEvent ev, int axis, int pointer, int history) {
        if (Build.VERSION.SDK_INT >= 21) {
            return ev.getHistoricalAxisValue(axis, pointer, history);
        }
        return 0f;
    }

    void stop() {
        if (writer != null) {
            try {
                writer.flush();
            } catch (IOException ignored) {
            }
            closeQuietly();
            writer = null;
        }
    }

    private void closeQuietly() {
        if (writer != null) {
            try {
                writer.close();
            } catch (IOException ignored) {
            }
        }
    }

    private static void appendFloat(StringBuilder sb, float value, int decimals) {
        long scale = 1L;
        for (int i = 0; i < decimals; i++) {
            scale *= 10;
        }
        long scaled = Math.round((double) value * scale);
        if (scaled < 0) {
            sb.append('-');
            scaled = -scaled;
        }
        sb.append(scaled / scale);
        if (decimals > 0) {
            sb.append('.');
            long frac = scaled % scale;
            long div = scale / 10;
            while (div > 0) {
                sb.append((char) ('0' + (frac / div) % 10));
                div /= 10;
            }
        }
    }
}
