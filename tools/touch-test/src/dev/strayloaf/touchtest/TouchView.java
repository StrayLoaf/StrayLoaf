package dev.strayloaf.touchtest;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.RectF;
import android.os.SystemClock;
import android.util.SparseArray;
import android.view.MotionEvent;
import android.view.View;

import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/**
 * 全屏触摸观察视图。
 *
 * 所有绘制都在这一个 View 内完成：左侧是触点与轨迹，右侧是设备、采样率与
 * 每指原始值的实时读数。触摸事件由 Activity.dispatchTouchEvent 转发进来，
 * View 自身不消费事件，底部的按钮仍然可以正常点击。
 */
final class TouchView extends View {

    private static final int BG = 0xFF0B1015;
    private static final int GRID = 0xFF16222C;
    private static final int GRID_MAJOR = 0xFF1F303D;
    private static final int TEXT = 0xFFE6F1F7;
    private static final int TEXT_DIM = 0xFF8AA4B4;
    private static final int TEXT_FAINT = 0xFF5B7284;
    private static final int PANEL_BG = 0xF50B1015;
    private static final int PANEL_EDGE = 0xFF1E303D;

    private static final int TRAIL_POINTS = 160;

    private static final class Pointer {
        int id;
        int deviceId;
        int toolType;
        float x;
        float y;
        float rawX;
        float rawY;
        float pressure;
        float size;
        float touchMajor;
        float touchMinor;
        float toolMajor;
        float toolMinor;
        float orientation;
        float tilt;
    }

    private static final class Trail {
        final List<float[]> points = new ArrayList<>();
    }

    private final RateStats stats = new RateStats();
    private final TouchRecorder recorder = new TouchRecorder();
    private final List<TouchDevices.Info> devices;
    private final String logDir;

    private final SparseArray<Pointer> pointers = new SparseArray<>();
    private final SparseArray<Trail> trails = new SparseArray<>();

    private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint stroke = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint textPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint textSmall = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint textMono = new Paint(Paint.ANTI_ALIAS_FLAG);

    private final int[] location = new int[2];

    private long lastFrameUs = -1;
    private int lastAction = -1;
    private int lastDeviceId = -1;
    private float viewOffsetX;
    private float viewOffsetY;
    private float panelLeft;

    TouchView(Context context) {
        super(context);
        setBackgroundColor(BG);
        devices = TouchDevices.collect(context);
        java.io.File dir = new java.io.File(context.getExternalFilesDir(null), "logs");
        logDir = dir.getAbsolutePath();

        textPaint.setColor(TEXT);
        textPaint.setTextSize(sp(15));
        textSmall.setColor(TEXT_DIM);
        textSmall.setTextSize(sp(12));
        textMono.setColor(TEXT);
        textMono.setTextSize(sp(14));
        textMono.setTypeface(android.graphics.Typeface.MONOSPACE);

        stroke.setStyle(Paint.Style.STROKE);
        fill.setStyle(Paint.Style.FILL);
    }

    TouchRecorder recorder() {
        return recorder;
    }

    RateStats stats() {
        return stats;
    }

    List<TouchDevices.Info> devices() {
        return devices;
    }

    /** 由 Activity.dispatchTouchEvent 调用，处理屏幕上发生的一切触摸。 */
    void observe(MotionEvent ev) {
        if (ev == null) {
            return;
        }
        getLocationOnScreen(location);
        viewOffsetX = location[0];
        viewOffsetY = location[1];

        long recvUs = SystemClock.elapsedRealtimeNanos() / 1000L;
        int historySize = ev.getHistorySize();
        int pointerCount = ev.getPointerCount();
        long[] times = new long[historySize + 1];
        for (int h = 0; h < historySize; h++) {
            times[h] = ev.getHistoricalEventTime(h) * 1000L;
        }
        times[historySize] = ev.getEventTime() * 1000L;
        long frameUs = times[historySize];
        long frameDt = lastFrameUs > 0 ? frameUs - lastFrameUs : 0;
        lastFrameUs = frameUs;

        stats.onFrame(times, pointerCount);
        if (recorder.isRecording()) {
            recorder.onEvent(ev, recvUs, times, frameDt,
                    Math.round(viewOffsetX), Math.round(viewOffsetY));
        }

        updatePointers(ev);
        updateTrails(ev);
        lastAction = ev.getActionMasked();
        lastDeviceId = ev.getDeviceId();
        invalidate();
    }

    private void updatePointers(MotionEvent ev) {
        int action = ev.getActionMasked();
        int pointerCount = ev.getPointerCount();
        if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
            pointers.clear();
            return;
        }
        int skip = (action == MotionEvent.ACTION_POINTER_UP) ? ev.getActionIndex() : -1;
        for (int i = 0; i < pointerCount; i++) {
            if (i == skip) {
                continue;
            }
            int id = ev.getPointerId(i);
            Pointer p = pointers.get(id);
            if (p == null) {
                p = new Pointer();
                p.id = id;
                pointers.put(id, p);
            }
            p.deviceId = ev.getDeviceId();
            p.toolType = ev.getToolType(i);
            p.x = ev.getX(i);
            p.y = ev.getY(i);
            if (android.os.Build.VERSION.SDK_INT >= 29) {
                p.rawX = ev.getRawX(i);
                p.rawY = ev.getRawY(i);
            } else {
                p.rawX = p.x + viewOffsetX;
                p.rawY = p.y + viewOffsetY;
            }
            p.pressure = ev.getPressure(i);
            p.size = ev.getSize(i);
            p.touchMajor = ev.getTouchMajor(i);
            p.touchMinor = ev.getTouchMinor(i);
            p.toolMajor = ev.getToolMajor(i);
            p.toolMinor = ev.getToolMinor(i);
            p.orientation = ev.getOrientation(i);
            p.tilt = android.os.Build.VERSION.SDK_INT >= 29
                    ? ev.getAxisValue(MotionEvent.AXIS_TILT, i) : 0f;
        }
        if (skip >= 0) {
            pointers.remove(ev.getPointerId(skip));
        }
    }

    /** 历史点也进入轨迹，高报告率下曲线才连续。 */
    private void updateTrails(MotionEvent ev) {
        int historySize = ev.getHistorySize();
        int pointerCount = ev.getPointerCount();
        for (int h = 0; h < historySize; h++) {
            for (int i = 0; i < pointerCount; i++) {
                addTrailPoint(ev.getPointerId(i), ev.getHistoricalX(i, h), ev.getHistoricalY(i, h));
            }
        }
        for (int i = 0; i < pointerCount; i++) {
            addTrailPoint(ev.getPointerId(i), ev.getX(i), ev.getY(i));
        }
        if (ev.getActionMasked() == MotionEvent.ACTION_UP
                || ev.getActionMasked() == MotionEvent.ACTION_CANCEL) {
            trails.clear();
        }
        if (ev.getActionMasked() == MotionEvent.ACTION_POINTER_UP) {
            trails.remove(ev.getPointerId(ev.getActionIndex()));
        }
    }

    private void addTrailPoint(int id, float x, float y) {
        Trail trail = trails.get(id);
        if (trail == null) {
            trail = new Trail();
            trails.put(id, trail);
        }
        List<float[]> pts = trail.points;
        if (!pts.isEmpty()) {
            float[] last = pts.get(pts.size() - 1);
            if (Math.abs(last[0] - x) < 0.01f && Math.abs(last[1] - y) < 0.01f) {
                return;
            }
        }
        pts.add(new float[]{x, y});
        while (pts.size() > TRAIL_POINTS) {
            pts.remove(0);
        }
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        panelLeft = Math.round(Math.max(w * 0.40f, dp(420)));
        panelLeft = Math.min(panelLeft, w - dp(240));
    }

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        int w = getWidth();
        int h = getHeight();

        drawGrid(canvas, w, h);
        drawTrails(canvas);
        drawPointers(canvas);
        drawPanel(canvas, w, h);

        // 统计窗口随时间收缩，没有新事件时也让 Hz 回落
        stats.prune(SystemClock.uptimeMillis() * 1000L);
        if (isShown()) {
            postInvalidateDelayed(200);
        }
    }

    private void drawGrid(Canvas canvas, int w, int h) {
        stroke.setColor(GRID);
        stroke.setStrokeWidth(1f);
        int step = Math.round(dp(100));
        for (int x = 0; x < w; x += step) {
            canvas.drawLine(x, 0, x, h, stroke);
        }
        for (int y = 0; y < h; y += step) {
            canvas.drawLine(0, y, w, y, stroke);
        }
        stroke.setColor(GRID_MAJOR);
        for (int x = 0; x < w; x += step * 2) {
            canvas.drawLine(x, 0, x, h, stroke);
        }
        for (int y = 0; y < h; y += step * 2) {
            canvas.drawLine(0, y, w, y, stroke);
        }
    }

    private void drawTrails(Canvas canvas) {
        for (int t = 0; t < trails.size(); t++) {
            int id = trails.keyAt(t);
            Trail trail = trails.valueAt(t);
            List<float[]> pts = trail.points;
            if (pts.size() < 2) {
                continue;
            }
            float hue = hueOf(id);
            stroke.setColor(Color.HSVToColor(new float[]{hue, 0.55f, 0.95f}));
            stroke.setStrokeWidth(dp(3));
            for (int i = 1; i < pts.size(); i++) {
                float[] a = pts.get(i - 1);
                float[] b = pts.get(i);
                canvas.drawLine(a[0], a[1], b[0], b[1], stroke);
            }
        }
    }

    private void drawPointers(Canvas canvas) {
        for (int i = 0; i < pointers.size(); i++) {
            Pointer p = pointers.valueAt(i);
            float hue = hueOf(p.id);
            float radius = p.toolMajor > 0 ? p.toolMajor / 2f
                    : p.touchMajor > 0 ? p.touchMajor / 2f : dp(22);
            radius = Math.max(dp(8), Math.min(dp(220), radius));

            fill.setColor(Color.HSVToColor(54, new float[]{hue, 0.75f, 1f}));
            canvas.drawCircle(p.x, p.y, radius, fill);

            stroke.setColor(Color.HSVToColor(220, new float[]{hue, 0.75f, 1f}));
            stroke.setStrokeWidth(dp(2));
            canvas.drawCircle(p.x, p.y, radius, stroke);

            float pressureRadius = radius * Math.max(0.12f, Math.min(1f, p.pressure));
            fill.setColor(Color.HSVToColor(120, new float[]{hue, 0.85f, 1f}));
            canvas.drawCircle(p.x, p.y, pressureRadius, fill);

            stroke.setColor(Color.HSVToColor(90, new float[]{hue, 0.5f, 1f}));
            stroke.setStrokeWidth(dp(1));
            canvas.drawLine(p.x - dp(40), p.y, p.x + dp(40), p.y, stroke);
            canvas.drawLine(p.x, p.y - dp(40), p.x, p.y + dp(40), stroke);

            textMono.setColor(TEXT);
            canvas.drawText(Integer.toString(p.id),
                    p.x - textMono.measureText(Integer.toString(p.id)) / 2f,
                    p.y - dp(6), textMono);

            String raw = fmt(p.rawX, 1) + "," + fmt(p.rawY, 1);
            textSmall.setColor(TEXT);
            canvas.drawText(raw, p.x + dp(10), p.y + radius + dp(14), textSmall);
        }
    }

    private void drawPanel(Canvas canvas, int w, int h) {
        RectF panel = new RectF(panelLeft, 0, w, h);
        fill.setColor(PANEL_BG);
        canvas.drawRect(panel, fill);
        stroke.setColor(PANEL_EDGE);
        stroke.setStrokeWidth(1f);
        canvas.drawLine(panelLeft, 0, panelLeft, h, stroke);

        float x = panelLeft + dp(22);
        float right = w - dp(18);
        float y = dp(30);
        float lineHeight = textPaint.getFontSpacing() * 1.25f;

        List<String> lines = buildLines();
        textPaint.setColor(TEXT);
        textSmall.setColor(TEXT_DIM);
        textMono.setColor(TEXT);

        for (String line : lines) {
            if (line.isEmpty()) {
                y += lineHeight * 0.45f;
                continue;
            }
            if (y > h - dp(12)) {
                break;
            }
            if (line.startsWith("##")) {
                textPaint.setColor(TEXT_DIM);
                textPaint.setTextSize(sp(12));
                canvas.drawText(line.substring(2), x, y, textPaint);
                y += lineHeight;
                textPaint.setColor(TEXT);
                textPaint.setTextSize(sp(15));
                continue;
            }
            Paint paint = line.startsWith("|") ? textMono : textPaint;
            String body = line.startsWith("|") ? line.substring(1) : line;
            canvas.save();
            canvas.clipRect(panelLeft, 0, w, h);
            canvas.drawText(body, x, y, paint);
            canvas.restore();
            y += lineHeight;
        }
    }

    private List<String> buildLines() {
        List<String> lines = new ArrayList<>(64);
        lines.add("触摸测试");
        lines.add("##设备");
        if (devices.isEmpty()) {
            lines.add("未发现触摸设备");
        } else {
            for (TouchDevices.Info d : devices) {
                lines.add(d.id + "  " + d.name);
                lines.add("##  " + d.source + "  " + d.axes);
            }
        }
        if (lastDeviceId >= 0) {
            lines.add("##活动 " + lastDeviceId + "  " + actionName(lastAction));
        }
        lines.add("");
        lines.add("##采样");
        lines.add("|样本 " + fmt(stats.sampleHz(), 1) + " Hz   帧 " + fmt(stats.frameHz(), 1) + " Hz");
        lines.add("|合并 " + fmt(stats.mergeAverage(), 2) + " 点/帧  历史 " + stats.lastHistorySize());
        lines.add("|间隔 " + fmt(stats.avgDtUs() / 1000.0, 2) + " ms  "
                + fmt(stats.minDtUs() / 1000.0, 2) + "~" + fmt(stats.maxDtUs() / 1000.0, 2) + " ms");
        lines.add("|累计 " + stats.sampleCount() + " 样本  " + stats.frameCount()
                + " 帧  " + stats.multiFrameCount() + " 合并帧");
        lines.add("");
        lines.add("##指针 " + pointers.size());
        if (pointers.size() == 0) {
            lines.add("抬起手指以结束");
        }
        for (int i = 0; i < pointers.size(); i++) {
            Pointer p = pointers.valueAt(i);
            float hue = hueOf(p.id);
            lines.add("|- " + p.id + "  raw " + fmt(p.rawX, 1) + "," + fmt(p.rawY, 1)
                    + "  " + fmt(p.pressure * 100f, 0) + "%");
            lines.add("|  size " + fmt(p.size, 4) + "  MJ " + fmt(p.touchMajor, 1)
                    + "  MN " + fmt(p.touchMinor, 1));
            lines.add("|  tool " + fmt(p.toolMajor, 1) + "/" + fmt(p.toolMinor, 1)
                    + "  ang " + fmt(Math.toDegrees(p.orientation / 1000.0), 0) + "°");
            lines.add("|  " + TouchDevices.toolName(p.toolType) + "  dev " + p.deviceId);
        }
        lines.add("");
        lines.add("##记录");
        if (recorder.isRecording()) {
            lines.add("|进行中  " + recorder.rows() + " 行");
            lines.add("|" + (recorder.file() == null ? "?" : recorder.file().getName()));
        } else {
            lines.add("|未开始");
        }
        lines.add("");
        lines.add("##提示");
        lines.add("点按开始记录，数据目录如下");
        lines.add("|" + logDir);
        return lines;
    }

    private static int hueOf(int id) {
        return (id * 67 + 200) % 360;
    }

    private static String fmt(double v, int decimals) {
        return String.format(Locale.US, "%." + decimals + "f", v);
    }

    private static String actionName(int action) {
        switch (action) {
            case MotionEvent.ACTION_DOWN:
                return "DOWN";
            case MotionEvent.ACTION_UP:
                return "UP";
            case MotionEvent.ACTION_MOVE:
                return "MOVE";
            case MotionEvent.ACTION_CANCEL:
                return "CANCEL";
            case MotionEvent.ACTION_POINTER_DOWN:
                return "PTR_DOWN";
            case MotionEvent.ACTION_POINTER_UP:
                return "PTR_UP";
            default:
                return "ACTION " + action;
        }
    }

    private float dp(float v) {
        return v * getResources().getDisplayMetrics().density;
    }

    private float sp(float v) {
        return v * getResources().getDisplayMetrics().scaledDensity;
    }
}
