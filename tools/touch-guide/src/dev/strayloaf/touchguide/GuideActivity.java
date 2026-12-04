package dev.strayloaf.touchguide;

import android.app.Activity;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.media.AudioManager;
import android.media.ToneGenerator;
import android.os.Build;
import android.os.Bundle;
import android.os.SystemClock;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.view.Choreographer;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;

import java.io.BufferedWriter;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.OutputStreamWriter;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;

/**
 * 静止触摸采样引导。
 *
 * 人类无法靠目测控制落点与时长，因此每个靶位由应用指定坐标、由应用计时：
 * 手指进入圆环即开始 5 秒倒计时，到点提示抬起，间隔 3 秒换下一个靶位。
 * 全程把阶段切换时刻以单调时钟微秒写进 CSV，供 evdev 采集按时间对齐。
 */
public final class GuideActivity extends Activity {

    private GuideView view;
    private ToneGenerator tone;
    private Vibrator vibrator;
    private CueLog log;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

        // 本板音频链尚未全部就绪时 ToneGenerator 会抛 Init failed；提示音改用
        // 可选的通道，视觉与振动照常给提示
        try {
            tone = new ToneGenerator(AudioManager.STREAM_MUSIC, 100);
        } catch (RuntimeException e) {
            tone = null;
        }
        vibrator = (Vibrator) getSystemService(VIBRATOR_SERVICE);

        File dir = new File(getExternalFilesDir(null), "logs");
        if (!dir.exists() && !dir.mkdirs()) {
            dir = getFilesDir();
        }
        String stamp = new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(new Date());
        log = new CueLog(new File(dir, "guide-" + stamp + ".csv"));

        view = new GuideView(this, log);
        setContentView(view);
        // 必须在 setContentView 之后：DecorView 尚未创建时 getInsetsController 会抛异常
        hideSystemBars();
    }

    @Override
    protected void onDestroy() {
        if (view != null) {
            view.stop();
        }
        if (log != null) {
            log.close();
        }
        if (tone != null) {
            tone.release();
            tone = null;
        }
        super.onDestroy();
    }

    /** 阶段提示：短促单声开始，双声结束，低频一声表示这次不算。 */
    void cue(int kind) {
        if (tone != null) {
            switch (kind) {
                case GuideView.CUE_START:
                    tone.startTone(ToneGenerator.TONE_PROP_BEEP, 90);
                    break;
                case GuideView.CUE_END:
                    tone.startTone(ToneGenerator.TONE_PROP_BEEP2, 140);
                    break;
                default:
                    tone.startTone(ToneGenerator.TONE_PROP_NACK, 160);
                    break;
            }
        }
        if (vibrator != null && vibrator.hasVibrator()) {
            long ms = kind == GuideView.CUE_END ? 60 : 25;
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                vibrator.vibrate(VibrationEffect.createOneShot(ms, 120));
            } else {
                vibrator.vibrate(ms);
            }
        }
    }

    @SuppressWarnings("deprecation")
    private void hideSystemBars() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            WindowInsetsController c = getWindow().getInsetsController();
            if (c != null) {
                c.hide(WindowInsets.Type.systemBars());
                c.setSystemBarsBehavior(
                        WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            }
        } else {
            getWindow().getDecorView().setSystemUiVisibility(
                    View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                            | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                            | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                            | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                            | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                            | View.SYSTEM_UI_FLAG_FULLSCREEN);
        }
    }

    /** 阶段切换记录。事件名固定，分析脚本按 mono_us 与 evreader 的 mono_us 对齐。 */
    static final class CueLog {
        private BufferedWriter writer;

        CueLog(File file) {
            try {
                writer = new BufferedWriter(new OutputStreamWriter(
                        new FileOutputStream(file), StandardCharsets.UTF_8), 8192);
                writer.write("# touch-guide cue log v1\n");
                writer.write("# started " + new SimpleDateFormat("yyyy-MM-dd HH:mm:ss.SSS",
                        Locale.US).format(new Date()) + "\n");
                writer.write("# columns mono_us,event,step,target_x,target_y,"
                        + "touch_x,touch_y,note\n");
                writer.flush();
            } catch (IOException e) {
                writer = null;
            }
        }

        BufferedWriter writer() {
            return writer;
        }

        void close() {
            if (writer != null) {
                try {
                    writer.close();
                } catch (IOException ignored) {
                    // 关闭失败不影响退出
                }
                writer = null;
            }
        }

        void line(String s) {
            if (writer == null) {
                return;
            }
            try {
                writer.write(s);
                writer.write('\n');
                writer.flush();
            } catch (IOException e) {
                close();
            }
        }
    }

    /**
     * 引导画面。
     *
     * 靶位按电极间距的整数倍铺开，便于分析按电极相位分箱；间距在初始化时由
     * 面板尺寸推出（逻辑坐标 X 51.2 px、Y 50 px）。落点由应用记录，不要求人
     * 对得准，只要求按住期间不动。
     */
    static final class GuideView extends View implements Choreographer.FrameCallback {

        static final int CUE_START = 0;
        static final int CUE_END = 1;
        static final int CUE_BAD = 2;

        private static final int READY = 0;
        private static final int HOLD = 1;
        private static final int LIFT = 2;
        private static final int REST = 3;
        private static final int DONE = 4;

        private static final long HOLD_NS = 5_000_000_000L;
        private static final long REST_NS = 3_000_000_000L;
        /** 落点容差：手指质心落在这个半径内才开始计时，约两个电极间距 */
        private static final float TOLERANCE_PX = 110f;
        /** 靶位相对屏幕中心，单位 px；约一个电极间距为一档 */
        private static final float[][] OFFSETS = {
                {0, 0}, {48, 0}, {-48, 0}, {0, 48}, {0, -48}, {48, 48}, {-48, -48}, {0, 0},
        };

        private final GuideActivity host;
        private final CueLog log;
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final RectF arcRect = new RectF();
        private final float density;

        private int width;
        private int height;
        private Choreographer choreographer;

        private int phase = READY;
        private int step;
        private long phaseStartNs;
        /** HOLD 期间的落点与统计 */
        private float touchX = Float.NaN;
        private float touchY = Float.NaN;
        private int pointers;
        private long sumCount;
        private double sumX;
        private double sumY;
        private double sumX2;
        private double sumY2;
        /** 阶段切换后的短暂闪烁，弥补无声环境 */
        private long flashUntilNs;

        GuideView(GuideActivity host, CueLog log) {
            super(host);
            this.host = host;
            this.log = log;
            this.density = getResources().getDisplayMetrics().density;
            paint.setStrokeCap(Paint.Cap.ROUND);
            setKeepScreenOn(true);
        }

        void stop() {
            if (choreographer != null) {
                choreographer.removeFrameCallback(this);
            }
        }

        @Override
        protected void onAttachedToWindow() {
            super.onAttachedToWindow();
            choreographer = Choreographer.getInstance();
            choreographer.postFrameCallback(this);
        }

        @Override
        protected void onDetachedFromWindow() {
            stop();
            super.onDetachedFromWindow();
        }

        @Override
        protected void onSizeChanged(int w, int h, int oldw, int oldh) {
            width = w;
            height = h;
            float pitchX = w / 50f;   // 面板 50 条行电极
            float pitchY = h / 32f;   // 面板 32 条列电极
            log.line(String.format(Locale.US,
                    "# display %dx%d pitch %.3f %.3f hold_ms %d rest_ms %d steps %d",
                    w, h, pitchX, pitchY, HOLD_NS / 1_000_000L, REST_NS / 1_000_000L,
                    OFFSETS.length));
            logEvent("size", null);
        }

        private float targetX() {
            return width / 2f + OFFSETS[step][0];
        }

        private float targetY() {
            return height / 2f + OFFSETS[step][1];
        }

        private void logEvent(String event, String note) {
            StringBuilder sb = new StringBuilder(128);
            sb.append(nowUs()).append(',').append(event).append(',')
                    .append(step + 1).append(',')
                    .append(String.format(Locale.US, "%.1f,%.1f,", targetX(), targetY()));
            if (Float.isNaN(touchX)) {
                sb.append(",");
            } else {
                sb.append(String.format(Locale.US, "%.2f,%.2f,", touchX, touchY));
            }
            if (note != null) {
                sb.append(note);
            }
            log.line(sb.toString());
        }

        private static long nowUs() {
            // Android 的 nanoTime 走 CLOCK_MONOTONIC，与 evreader 的 mono_us 同一时钟
            return System.nanoTime() / 1000L;
        }

        private void enter(int newPhase) {
            phase = newPhase;
            phaseStartNs = System.nanoTime();
            flashUntilNs = phaseStartNs + 300_000_000L;
            if (newPhase == HOLD) {
                sumCount = 0;
                sumX = sumY = sumX2 = sumY2 = 0;
            }
        }

        @Override
        public void doFrame(long frameTimeNanos) {
            long elapsed = System.nanoTime() - phaseStartNs;
            switch (phase) {
                case HOLD:
                    if (pointers == 0) {
                        // 提前抬起：本次作废，回到等待
                        logEvent("abort", null);
                        host.cue(CUE_BAD);
                        enter(READY);
                        break;
                    }
                    if (elapsed >= HOLD_NS) {
                        double meanX = sumCount > 0 ? sumX / sumCount : Double.NaN;
                        double meanY = sumCount > 0 ? sumY / sumCount : Double.NaN;
                        double sdX = sumCount > 1
                                ? Math.sqrt(sumX2 / sumCount - meanX * meanX) : 0;
                        double sdY = sumCount > 1
                                ? Math.sqrt(sumY2 / sumCount - meanY * meanY) : 0;
                        String note = String.format(Locale.US,
                                "n=%d mean=%.2f,%.2f sd=%.2f,%.2f",
                                sumCount, meanX, meanY, sdX, sdY);
                        logEvent("hold_end", note);
                        host.cue(CUE_END);
                        enter(LIFT);
                    }
                    break;
                case LIFT:
                    if (pointers == 0) {
                        logEvent("up", null);
                        enter(REST);
                    }
                    break;
                case REST:
                    if (elapsed >= REST_NS) {
                        if (step + 1 >= OFFSETS.length) {
                            enter(DONE);
                            logEvent("done", null);
                        } else {
                            step++;
                            enter(READY);
                            logEvent("ready", null);
                        }
                    }
                    break;
                default:
                    break;
            }
            invalidate();
            choreographer.postFrameCallback(this);
        }

        @Override
        public boolean onTouchEvent(MotionEvent ev) {
            switch (ev.getActionMasked()) {
                case MotionEvent.ACTION_DOWN:
                    touchX = ev.getX();
                    touchY = ev.getY();
                    pointers = ev.getPointerCount();
                    if (phase == READY) {
                        float dx = touchX - targetX();
                        float dy = touchY - targetY();
                        if (ev.getPointerCount() == 1
                                && Math.hypot(dx, dy) <= TOLERANCE_PX) {
                            logEvent("down", null);
                            host.cue(CUE_START);
                            enter(HOLD);
                        } else {
                            logEvent("down_far", null);
                            host.cue(CUE_BAD);
                        }
                    }
                    break;
                case MotionEvent.ACTION_MOVE:
                case MotionEvent.ACTION_POINTER_DOWN:
                case MotionEvent.ACTION_POINTER_UP:
                    pointers = ev.getPointerCount()
                            - (ev.getActionMasked() == MotionEvent.ACTION_POINTER_UP ? 1 : 0);
                    touchX = ev.getX();
                    touchY = ev.getY();
                    if (phase == HOLD) {
                        sumCount++;
                        sumX += touchX;
                        sumY += touchY;
                        sumX2 += touchX * touchX;
                        sumY2 += touchY * touchY;
                    }
                    break;
                case MotionEvent.ACTION_UP:
                case MotionEvent.ACTION_CANCEL:
                    pointers = 0;
                    break;
                default:
                    break;
            }
            return true;
        }

        @Override
        protected void onDraw(Canvas canvas) {
            canvas.drawColor(Color.BLACK);
            paint.setTypeface(Typeface.create("sans-serif", Typeface.NORMAL));

            float tx = targetX();
            float ty = targetY();

            // 靶心：十字加内圈；外圈是落点提示
            paint.setStyle(Paint.Style.STROKE);
            paint.setStrokeWidth(3 * density);
            paint.setColor(0xFF4FC3F7);
            canvas.drawCircle(tx, ty, 30 * density, paint);
            canvas.drawLine(tx - 46 * density, ty, tx + 46 * density, ty, paint);
            canvas.drawLine(tx, ty - 46 * density, tx, ty + 46 * density, paint);
            paint.setStyle(Paint.Style.FILL);
            canvas.drawCircle(tx, ty, 4 * density, paint);

            // 阶段进度环
            float progress = 0;
            int ringColor = 0xFF2E4A5A;
            if (phase == HOLD) {
                progress = Math.min(1f, (System.nanoTime() - phaseStartNs) / (float) HOLD_NS);
                ringColor = 0xFF4FC3F7;
            } else if (phase == REST) {
                progress = Math.min(1f, (System.nanoTime() - phaseStartNs) / (float) REST_NS);
                ringColor = 0xFF3E6B4A;
            }
            paint.setStyle(Paint.Style.STROKE);
            paint.setStrokeWidth(10 * density);
            paint.setColor(ringColor);
            arcRect.set(tx - 74 * density, ty - 74 * density,
                    tx + 74 * density, ty + 74 * density);
            canvas.drawArc(arcRect, -90f, 360f * progress, false, paint);

            // 阶段切换闪烁
            if (System.nanoTime() < flashUntilNs) {
                paint.setStrokeWidth(22 * density);
                paint.setColor(phase == HOLD ? 0xFFFFFFFF : 0xFF69F0AE);
                canvas.drawCircle(tx, ty, 74 * density, paint);
            }

            // 文案
            paint.setStyle(Paint.Style.FILL);
            paint.setColor(Color.WHITE);
            paint.setTextSize(64);
            paint.setTextAlign(Paint.Align.CENTER);
            String title;
            String sub;
            long left = 0;
            switch (phase) {
                case READY:
                    title = "把一根手指放到圆环里";
                    sub = "放上去即开始计数，按住期间不要动";
                    break;
                case HOLD:
                    left = Math.max(0, HOLD_NS - (System.nanoTime() - phaseStartNs));
                    title = "按住不动";
                    sub = String.format(Locale.US, "%.1f s", left / 1e9);
                    break;
                case LIFT:
                    title = "抬起手指";
                    sub = "抬起后开始休息";
                    break;
                case REST:
                    left = Math.max(0, REST_NS - (System.nanoTime() - phaseStartNs));
                    title = "休息，准备下一个位置";
                    sub = String.format(Locale.US, "%.1f s", left / 1e9);
                    break;
                default:
                    title = "全部完成";
                    sub = "可以退出，日志已保存";
                    break;
            }
            canvas.drawText(title, tx, ty - 150 * density, paint);
            paint.setTextSize(48);
            paint.setColor(0xFFB0BEC5);
            canvas.drawText(sub, tx, ty + 170 * density, paint);

            // 底栏：进度与实时落点
            paint.setTextAlign(Paint.Align.LEFT);
            paint.setTextSize(40);
            paint.setColor(0xFF90A4AE);
            canvas.drawText(String.format(Locale.US, "第 %d / %d 次", step + 1, OFFSETS.length),
                    60, height - 60f, paint);
            if (phase == HOLD && !Float.isNaN(touchX)) {
                paint.setTextAlign(Paint.Align.RIGHT);
                canvas.drawText(String.format(Locale.US, "落点 %.0f, %.0f  偏离 %.0f px",
                                touchX, touchY, Math.hypot(touchX - tx, touchY - ty)),
                        width - 60f, height - 60f, paint);
            }
        }
    }
}
