// SPDX-License-Identifier: GPL-3.0-or-later
package dev.strayloaf.videoprobe;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.content.res.Configuration;
import android.graphics.drawable.GradientDrawable;
import android.media.MediaCodecInfo;
import android.media.MediaFormat;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.HorizontalScrollView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.Arrays;
import java.util.Comparator;
import java.util.Date;
import java.util.List;
import java.util.Locale;

/** 视频解码探针的界面：画面区、会话读数、进度条、按钮与日志面板。 */
public final class MainActivity extends Activity
        implements VideoPlayer.Listener, SurfaceHolder.Callback {

    private static final int REQ_OPEN = 1;
    private static final int LOG_HEIGHT_DP = 180;

    private final ProbeLog log = new ProbeLog();
    private final Handler ui = new Handler(Looper.getMainLooper());
    private final StringBuilder logBuffer = new StringBuilder();

    private AspectLayout aspect;
    private SurfaceView surfaceView;
    private TextView statsView;
    private TextView positionView;
    private TextView logView;
    private ScrollView logScroll;
    private SeekBar seekBar;
    private Button playButton;
    private Button logButton;
    private Button engineButton;

    private volatile boolean surfaceReady;
    private boolean followTail = true;
    private boolean dragging;
    private boolean loopEnabled;
    private boolean verboseEnabled;
    private boolean captureMode;
    private boolean softMode;
    private boolean logVisible = true;
    private int dumpSerial;

    private Uri currentUri;
    private String currentMime;
    private String codecName;
    private long durationUs;
    private VideoPlayer player;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setContentView(buildUi());
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        surfaceView.getHolder().addCallback(this);
        log.setSink(line -> ui.post(() -> appendLog(line)));
        log.info("视频解码探针就绪：MediaExtractor 解封装，MediaCodec 解码，Surface 渲染");
        try {
            log.info("软解路径可用：ffmpeg " + SoftDecoder.version());
        } catch (Throwable t) {
            log.warn("软解路径不可用，只安装硬解: " + t);
        }
        handleIntent(getIntent());
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        handleIntent(intent);
    }

    @Override
    protected void onDestroy() {
        stopPlayer();
        super.onDestroy();
    }

    private View buildUi() {
        FrameLayout root = new FrameLayout(this);

        LinearLayout column = new LinearLayout(this);
        column.setOrientation(LinearLayout.VERTICAL);
        column.setBackgroundColor(0xFF0B1015);

        aspect = new AspectLayout(this);
        surfaceView = new SurfaceView(this);
        aspect.addView(surfaceView, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT,
                Gravity.CENTER));
        column.addView(aspect, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));

        LinearLayout seekRow = new LinearLayout(this);
        seekRow.setGravity(Gravity.CENTER_VERTICAL);
        seekRow.setPadding(dp(12), 0, dp(12), 0);
        seekBar = new SeekBar(this);
        seekBar.setMax(1000);
        seekBar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar bar, int progress, boolean fromUser) {
                if (fromUser) {
                    positionView.setText(String.format(Locale.US, "%d%%",
                            progress * 100 / Math.max(1, bar.getMax())));
                }
            }

            @Override
            public void onStartTrackingTouch(SeekBar bar) {
                dragging = true;
            }

            @Override
            public void onStopTrackingTouch(SeekBar bar) {
                dragging = false;
                if (player != null && durationUs > 0) {
                    player.seekTo((long) (bar.getProgress() / (double) bar.getMax() * durationUs));
                }
            }
        });
        positionView = mono(11, 0xFF9FB6C6);
        positionView.setGravity(Gravity.END);
        positionView.setMinWidth(dp(96));
        positionView.setText("--:--");
        seekRow.addView(seekBar, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        seekRow.addView(positionView);
        column.addView(seekRow);

        HorizontalScrollView scroller = new HorizontalScrollView(this);
        scroller.setHorizontalScrollBarEnabled(false);
        LinearLayout row = new LinearLayout(this);
        row.setPadding(dp(8), dp(4), dp(8), dp(4));
        playButton = addButton(row, R.string.play, this::togglePlayback);
        addButton(row, R.string.open, this::pickFile);
        addButton(row, R.string.list, this::listLocalFiles);
        addButton(row, R.string.step, this::stepFrame);
        addButton(row, R.string.loop, this::toggleLoop);
        addButton(row, R.string.capture, this::toggleCapture);
        addButton(row, R.string.codec, this::chooseCodec);
        engineButton = addButton(row, R.string.hard, this::toggleEngine);
        addButton(row, R.string.frame, this::toggleVerbose);
        logButton = addButton(row, R.string.log, this::toggleLog);
        addButton(row, R.string.export, this::exportLog);
        addButton(row, R.string.reset, this::resetSession);
        scroller.addView(row);
        column.addView(scroller);

        logScroll = new ScrollView(this);
        logScroll.setOnScrollChangeListener((v, x, y, oldX, oldY) ->
                followTail = !v.canScrollVertically(1));
        logView = mono(9, 0xFFB7C9D6);
        logView.setPadding(dp(8), dp(4), dp(8), dp(4));
        logView.setTextIsSelectable(true);
        logScroll.addView(logView);
        column.addView(logScroll, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(LOG_HEIGHT_DP)));

        root.addView(column, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));

        statsView = mono(11, 0xFFE6F1F7);
        statsView.setBackgroundColor(0xB30B1015);
        statsView.setPadding(dp(8), dp(6), dp(8), dp(6));
        statsView.setText("就绪：打开一个视频文件。\n画面、解封装字段、组件能力与逐帧耗时都会写进下面的日志。");
        column.addView(statsView, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        return root;
    }

    private Button addButton(LinearLayout row, int textId, Runnable action) {
        Button button = new Button(this);
        button.setText(textId);
        button.setTextSize(13);
        button.setTextColor(0xFFE6F1F7);
        button.setAllCaps(false);
        button.setMinWidth(0);
        button.setMinimumWidth(0);
        button.setMinHeight(0);
        button.setMinimumHeight(0);
        button.setPadding(dp(16), dp(8), dp(16), dp(8));
        GradientDrawable background = new GradientDrawable();
        background.setColor(0xCC1B2A36);
        background.setCornerRadius(dp(20));
        background.setStroke(dp(1), 0xFF2A4050);
        button.setBackground(background);
        button.setOnClickListener(v -> action.run());
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
        params.leftMargin = dp(4);
        params.rightMargin = dp(4);
        row.addView(button, params);
        return button;
    }

    private TextView mono(int sp, int color) {
        TextView view = new TextView(this);
        view.setTypeface(android.graphics.Typeface.MONOSPACE);
        view.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        view.setTextColor(color);
        return view;
    }

    private void appendLog(String line) {
        if (logBuffer.length() > 0) {
            logBuffer.append('\n');
        }
        logBuffer.append(line);
        if (logBuffer.length() > 120_000) {
            logBuffer.delete(0, logBuffer.length() - 100_000);
        }
        logView.setText(logBuffer);
        if (followTail) {
            logScroll.post(() -> logScroll.fullScroll(View.FOCUS_DOWN));
        }
    }

    private void handleIntent(Intent intent) {
        if (intent == null) {
            return;
        }
        if ("soft".equals(intent.getStringExtra("engine"))) {
            softMode = true;
            engineButton.setText(R.string.soft);
            log.info("按启动参数选用软解路径");
        }
        Uri data = intent.getData();
        String path = intent.getStringExtra("file");
        if (data != null) {
            load(data);
        } else if (path != null) {
            load(Uri.fromFile(new File(path)));
        }
    }

    private void pickFile() {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("video/*");
        startActivityForResult(intent, REQ_OPEN);
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode == REQ_OPEN && resultCode == RESULT_OK && data != null) {
            Uri uri = data.getData();
            if (uri == null) {
                return;
            }
            try {
                getContentResolver().takePersistableUriPermission(uri,
                        Intent.FLAG_GRANT_READ_URI_PERMISSION);
            } catch (SecurityException e) {
                log.warn("保留读取权限失败，本次读取仍然有效: " + e);
            }
            load(uri);
        }
    }

    private void listLocalFiles() {
        File dir = getExternalFilesDir(null);
        File[] files = dir == null ? null : dir.listFiles((d, name) ->
                name.matches(".*\\.(mp4|mkv|webm|ts|m2ts|avi|mov|264|265|h264|hevc)$"));
        if (files == null || files.length == 0) {
            toast("目录为空：adb push <文件> " + (dir == null ? "" : dir.getAbsolutePath()) + "/");
            return;
        }
        Arrays.sort(files, Comparator.comparing(File::getName));
        String[] items = new String[files.length];
        for (int i = 0; i < files.length; i++) {
            items[i] = files[i].getName() + "  " + (files[i].length() / 1024) + " KiB";
        }
        new AlertDialog.Builder(this)
                .setTitle(dir.getAbsolutePath())
                .setItems(items, (dialog, which) -> load(Uri.fromFile(files[which])))
                .show();
    }

    private void load(Uri uri) {
        stopPlayer();
        currentUri = uri;
        currentMime = null;
        durationUs = 0;
        seekBar.setProgress(0);
        positionView.setText("--:--");
        log.info("打开 " + uri);
        startPlayback();
    }

    private void startPlayback() {
        stopPlayer();
        if (currentUri == null) {
            toast("先选择一个视频文件");
            return;
        }
        if (!surfaceReady) {
            log.info("Surface 尚未就绪，等它创建之后再开始");
            return;
        }
        // 软解只能往 Surface 贴图，采集模式只对硬解有效
        boolean capture = captureMode && !softMode;
        File dump = null;
        if (capture) {
            File dir = getExternalFilesDir(null);
            dump = new File(dir, "y-" + (++dumpSerial) + ".raw");
            log.info("采集模式输出到 " + dump);
        }
        player = new VideoPlayer(getContentResolver(), log, this, ui, currentUri,
                capture ? null : surfaceView.getHolder().getSurface(),
                codecName, loopEnabled, 1.0f, dump, verboseEnabled, softMode);
        new Thread(player, "video-decode").start();
        playButton.setText(R.string.pause);
    }

    private void stopPlayer() {
        VideoPlayer previous = player;
        player = null;
        if (previous != null) {
            previous.stopAndJoin(600);
        }
    }

    private void togglePlayback() {
        if (player == null) {
            startPlayback();
            return;
        }
        boolean paused = player.isPaused();
        player.setPaused(!paused);
        playButton.setText(paused ? R.string.pause : R.string.play);
    }

    private void stepFrame() {
        if (player == null) {
            startPlayback();
            return;
        }
        player.step();
        playButton.setText(R.string.play);
        log.info("单帧：放出下一片输出之后重新暂停");
    }

    private void toggleLoop() {
        loopEnabled = !loopEnabled;
        if (player != null) {
            player.setLoop(loopEnabled);
        }
        toast(loopEnabled ? "循环打开" : "循环关闭");
    }

    private void toggleVerbose() {
        verboseEnabled = !verboseEnabled;
        if (player != null) {
            player.setVerbose(verboseEnabled);
        }
        toast(verboseEnabled ? "逐帧日志打开" : "逐帧日志关闭");
    }

    private void toggleCapture() {
        captureMode = !captureMode;
        toast(captureMode ? "采集 Y 平面：不接 Surface" : "回到 Surface 渲染");
        if (currentUri != null) {
            startPlayback();
        }
    }

    private void toggleLog() {
        logVisible = !logVisible;
        logScroll.setVisibility(logVisible ? View.VISIBLE : View.GONE);
    }

    private void toggleEngine() {
        softMode = !softMode;
        engineButton.setText(softMode ? R.string.soft : R.string.hard);
        log.info("解码路径切换为" + (softMode ? "软解（ffmpeg）" : "硬解（MediaCodec）"));
        if (currentUri != null) {
            startPlayback();
        }
    }

    private void chooseCodec() {
        if (softMode) {
            toast("软解路径不使用 MediaCodec 组件，先切回硬解");
            return;
        }
        if (currentMime == null) {
            toast("先打开一个文件，读到 MIME 之后再选组件");
            return;
        }
        List<MediaCodecInfo> infos = CodecCatalog.decodersFor(currentMime);
        String frameworkDefault = CodecCatalog.defaultDecoder(currentMime);
        String[] items = new String[infos.size() + 1];
        items[0] = "框架默认（" + frameworkDefault + "）";
        for (int i = 0; i < infos.size(); i++) {
            items[i + 1] = infos.get(i).getName() + " " + CodecCatalog.kind(infos.get(i));
        }
        new AlertDialog.Builder(this)
                .setTitle("解码组件 · " + currentMime)
                .setItems(items, (dialog, which) -> {
                    codecName = which == 0 ? null : infos.get(which - 1).getName();
                    log.info("选择组件 " + (codecName == null ? "框架默认" : codecName));
                    if (currentUri != null) {
                        startPlayback();
                    }
                })
                .show();
    }

    private void exportLog() {
        File dir = getExternalFilesDir(null);
        String stamp = new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(new Date());
        File out = new File(dir, "probe-" + stamp + ".log");
        try (FileOutputStream stream = new FileOutputStream(out)) {
            stream.write((statsView.getText() + "\n\n" + log.snapshot())
                    .getBytes(StandardCharsets.UTF_8));
            toast("已导出 " + out);
        } catch (IOException e) {
            toast("导出失败: " + e);
        }
    }

    private void resetSession() {
        log.clear();
        logBuffer.setLength(0);
        logView.setText("");
        statsView.setText("就绪：打开一个视频文件。");
        log.info("清空会话读数");
    }

    @Override
    public void onTrack(String mime, String codecLabel, int width, int height, long durationUs) {
        if (!softMode) {
            currentMime = mime;
        }
        this.durationUs = durationUs;
        aspect.setAspect(width, height);
        log.info("画面 " + width + "x" + height);
    }

    @Override
    public void onOutputFormat(MediaFormat format) {
        int width = (int) FormatDump.number(format, MediaFormat.KEY_WIDTH, 0);
        int height = (int) FormatDump.number(format, MediaFormat.KEY_HEIGHT, 0);
        if (width > 0 && height > 0) {
            aspect.setAspect(width, height);
        }
    }

    @Override
    public void onStats(String text) {
        statsView.setText(text);
    }

    @Override
    public void onPosition(long positionUs, long totalUs) {
        if (dragging || totalUs <= 0) {
            return;
        }
        seekBar.setProgress((int) Math.min(1000, Math.max(0, positionUs * 1000 / totalUs)));
        positionView.setText(formatTime(positionUs) + " / " + formatTime(totalUs));
    }

    @Override
    public void onFinished(String reason) {
        log.info("会话结束: " + reason);
        playButton.setText(R.string.play);
        if (reason.startsWith("失败")) {
            toast(reason);
        }
    }

    private static String formatTime(long microseconds) {
        long total = microseconds / 1_000_000;
        return String.format(Locale.US, "%02d:%02d", total / 60, total % 60);
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        surfaceReady = true;
        log.info("Surface 已创建 " + surfaceView.getWidth() + "x" + surfaceView.getHeight());
        if (currentUri != null && !captureMode && player == null) {
            startPlayback();
        }
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        log.info("Surface 尺寸变化 " + width + "x" + height);
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        surfaceReady = false;
        stopPlayer();
        log.info("Surface 已销毁，解码会话停止");
    }

    @Override
    public void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        log.info("配置变化：方向 " + newConfig.orientation);
    }

    private void toast(String message) {
        Toast.makeText(this, message, Toast.LENGTH_SHORT).show();
    }

    private int dp(int value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }

    /** MediaCodec 向 Surface 送帧时不保持宽高比，画面尺寸由界面按比例算出。 */
    private static final class AspectLayout extends FrameLayout {

        private int videoWidth;
        private int videoHeight;

        AspectLayout(Activity context) {
            super(context);
        }

        void setAspect(int width, int height) {
            if (width <= 0 || height <= 0) {
                return;
            }
            videoWidth = width;
            videoHeight = height;
            requestLayout();
        }

        @Override
        protected void onMeasure(int widthSpec, int heightSpec) {
            super.onMeasure(widthSpec, heightSpec);
            if (videoWidth <= 0 || videoHeight <= 0) {
                return;
            }
            int width = getMeasuredWidth();
            int height = getMeasuredHeight();
            int childWidth = width;
            int childHeight = height;
            if ((long) width * videoHeight > (long) height * videoWidth) {
                childWidth = (int) ((long) height * videoWidth / videoHeight);
            } else {
                childHeight = (int) ((long) width * videoHeight / videoWidth);
            }
            for (int i = 0; i < getChildCount(); i++) {
                getChildAt(i).measure(
                        MeasureSpec.makeMeasureSpec(childWidth, MeasureSpec.EXACTLY),
                        MeasureSpec.makeMeasureSpec(childHeight, MeasureSpec.EXACTLY));
            }
        }
    }
}
