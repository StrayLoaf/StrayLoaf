package dev.strayloaf.touchtest;

import android.app.Activity;
import android.graphics.Color;
import android.graphics.Rect;
import android.graphics.drawable.GradientDrawable;
import android.os.Build;
import android.os.Bundle;
import android.util.DisplayMetrics;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.view.WindowMetrics;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.Toast;

import java.io.File;

/**
 * 触摸测试工具入口。
 *
 * 事件统一在 dispatchTouchEvent 里交给 TouchView 观察，因此按钮、面板与空白区域
 * 上的触摸都会被记录和统计；按钮仍然按正常流程分发，不影响点击。
 */
public final class MainActivity extends Activity {

    private TouchView touchView;
    private Button recordButton;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        FrameLayout root = new FrameLayout(this);
        touchView = new TouchView(this);
        root.addView(touchView, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));

        LinearLayout bar = new LinearLayout(this);
        bar.setOrientation(LinearLayout.HORIZONTAL);
        bar.setGravity(Gravity.CENTER);
        bar.setPadding(dp(12), dp(4), dp(12), dp(4));

        recordButton = makeButton(getString(R.string.record));
        recordButton.setOnClickListener(v -> toggleRecord());
        Button clearButton = makeButton(getString(R.string.clear));
        clearButton.setOnClickListener(v -> {
            touchView.stats().reset();
            touchView.invalidate();
        });
        Button quitButton = makeButton(getString(R.string.quit));
        quitButton.setOnClickListener(v -> finish());

        LinearLayout.LayoutParams buttonParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        buttonParams.leftMargin = dp(6);
        buttonParams.rightMargin = dp(6);
        bar.addView(recordButton, buttonParams);
        bar.addView(clearButton, buttonParams);
        bar.addView(quitButton, buttonParams);

        FrameLayout.LayoutParams barParams = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL);
        barParams.bottomMargin = dp(18);
        root.addView(bar, barParams);

        setContentView(root);
        // decorView 在 setContentView 之后才存在，getInsetsController 依赖它
        enterImmersive();
    }

    /**
     * 返回 true 让窗口持续接收 MOVE/UP；否则没有任何 View 消费 DOWN 时，
     * 后续事件可能不再投递到 Activity。
     */
    @Override
    public boolean dispatchTouchEvent(MotionEvent ev) {
        if (touchView != null) {
            touchView.observe(ev);
        }
        super.dispatchTouchEvent(ev);
        return true;
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            enterImmersive();
        }
    }

    @Override
    protected void onDestroy() {
        if (touchView != null) {
            touchView.recorder().stop();
        }
        super.onDestroy();
    }

    private void toggleRecord() {
        TouchRecorder recorder = touchView.recorder();
        if (recorder.isRecording()) {
            recorder.stop();
            recordButton.setText(getString(R.string.record));
            Toast.makeText(this, "记录已停止", Toast.LENGTH_SHORT).show();
            touchView.invalidate();
            return;
        }
        DisplayMetrics dm = getResources().getDisplayMetrics();
        int[] screen = screenSize();
        File file = recorder.start(this, touchView.devices(),
                screen[0], screen[1], dm.density);
        if (file == null) {
            Toast.makeText(this, "无法创建日志文件", Toast.LENGTH_LONG).show();
            return;
        }
        recordButton.setText(getString(R.string.stop));
        Toast.makeText(this, file.getAbsolutePath(), Toast.LENGTH_LONG).show();
        touchView.invalidate();
    }

    private int[] screenSize() {
        if (Build.VERSION.SDK_INT >= 30) {
            WindowMetrics metrics = getWindowManager().getCurrentWindowMetrics();
            Rect bounds = metrics.getBounds();
            return new int[]{bounds.width(), bounds.height()};
        }
        DisplayMetrics dm = new DisplayMetrics();
        getWindowManager().getDefaultDisplay().getRealMetrics(dm);
        return new int[]{dm.widthPixels, dm.heightPixels};
    }

    private void enterImmersive() {
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        getWindow().setStatusBarColor(Color.BLACK);
        getWindow().setNavigationBarColor(Color.BLACK);
        if (Build.VERSION.SDK_INT >= 30) {
            getWindow().setDecorFitsSystemWindows(false);
            WindowInsetsController controller = getWindow().getInsetsController();
            if (controller != null) {
                controller.hide(WindowInsets.Type.systemBars());
                controller.setSystemBarsBehavior(
                        WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            }
        } else {
            getWindow().getDecorView().setSystemUiVisibility(
                    View.SYSTEM_UI_FLAG_FULLSCREEN
                            | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                            | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                            | View.SYSTEM_UI_FLAG_LAYOUT_STABLE);
        }
    }

    private Button makeButton(String label) {
        Button button = new Button(this);
        button.setText(label);
        button.setTextSize(13);
        button.setTextColor(0xFFE6F1F7);
        button.setAllCaps(false);
        button.setMinWidth(0);
        button.setMinimumWidth(0);
        button.setMinHeight(0);
        button.setMinimumHeight(0);
        button.setPadding(dp(18), dp(9), dp(18), dp(9));
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(0xCC1B2A36);
        bg.setCornerRadius(dp(20));
        bg.setStroke(dp(1), 0xFF2A4050);
        button.setBackground(bg);
        return button;
    }

    private int dp(int v) {
        return Math.round(v * getResources().getDisplayMetrics().density);
    }
}
