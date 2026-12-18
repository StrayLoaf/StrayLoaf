// SPDX-License-Identifier: GPL-3.0-or-later
// 取景覆盖层：焦点反馈、水平参考线与快门倒计时。

package org.strayloaf.camera;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Typeface;
import android.view.View;

final class CameraOverlayView extends View {
    static final int FOCUS_IDLE = 0;
    static final int FOCUS_SEARCHING = 1;
    static final int FOCUS_FOCUSED = 2;
    static final int FOCUS_FAILED = 3;

    private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Runnable clearFocusRunnable = () -> {
        focusState = FOCUS_IDLE;
        invalidate();
    };
    private boolean levelEnabled;
    private boolean hasRoll;
    private float roll;
    private float focusX;
    private float focusY;
    private long focusStart;
    private long focusStateStart;
    private int focusState = FOCUS_IDLE;
    private String countdown = "";

    CameraOverlayView(Context context) {
        super(context);
        setClickable(false);
        setFocusable(false);
    }

    void setLevelEnabled(boolean enabled) {
        levelEnabled = enabled;
        invalidate();
    }

    void setRoll(float degrees, boolean valid) {
        roll = degrees;
        hasRoll = valid;
        if (levelEnabled) {
            invalidate();
        }
    }

    void showFocus(float x, float y, int state) {
        removeCallbacks(clearFocusRunnable);
        focusX = x;
        focusY = y;
        focusStart = System.currentTimeMillis();
        focusStateStart = focusStart;
        focusState = state;
        if (state == FOCUS_FOCUSED || state == FOCUS_FAILED) {
            postDelayed(clearFocusRunnable, 1200);
        }
        invalidate();
    }

    void setFocusState(int state) {
        if (focusState == FOCUS_IDLE || focusState == state) {
            return;
        }
        if (focusState == FOCUS_FOCUSED || focusState == FOCUS_FAILED) {
            return;
        }
        focusState = state;
        focusStateStart = System.currentTimeMillis();
        removeCallbacks(clearFocusRunnable);
        if (state == FOCUS_FOCUSED || state == FOCUS_FAILED) {
            postDelayed(clearFocusRunnable, 1200);
        }
        invalidate();
    }

    void clearFocusIndicator() {
        removeCallbacks(clearFocusRunnable);
        focusState = FOCUS_IDLE;
        focusStart = 0;
        invalidate();
    }

    void setCountdown(String text) {
        String value = text == null ? "" : text;
        if (!countdown.equals(value)) {
            countdown = value;
            invalidate();
        }
    }

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        drawFocus(canvas);
        drawLevel(canvas);
        drawCountdown(canvas);
    }

    private void drawFocus(Canvas canvas) {
        if (focusState == FOCUS_IDLE) {
            return;
        }
        long now = System.currentTimeMillis();
        float radius = dp(22);
        float alpha = 0.9f;
        int color = 0xFFFFFF;
        if (focusState == FOCUS_SEARCHING) {
            float pulse = ((now - focusStateStart) % 900) / 900f;
            radius += dp(4) * pulse;
            alpha = 0.95f - 0.3f * pulse;
            postInvalidateOnAnimation();
        } else if (focusState == FOCUS_FOCUSED) {
            color = 0xFF7CFFB2;
        } else if (focusState == FOCUS_FAILED) {
            color = 0xFFFF6B6B;
        }
        paint.setStyle(Paint.Style.STROKE);
        paint.setStrokeWidth(dp(2.5f));
        paint.setColor(((int) (alpha * 230) << 24) | color);
        canvas.drawCircle(focusX, focusY, radius, paint);
        paint.setColor(((int) (alpha * 180) << 24) | color);
        canvas.drawCircle(focusX, focusY, dp(2.5f), paint);
    }

    private void drawLevel(Canvas canvas) {
        if (!levelEnabled || !hasRoll) {
            return;
        }
        boolean level = Math.abs(roll) < 1.5f;
        int color = level ? 0xFF7CFFB2 : 0xCCFFFFFF;
        paint.setStyle(Paint.Style.STROKE);
        paint.setStrokeWidth(dp(2));
        paint.setColor(color);
        float cx = getWidth() / 2f;
        float cy = getHeight() / 2f;
        float inner = dp(24);
        float outer = dp(150);
        canvas.save();
        canvas.rotate(roll, cx, cy);
        canvas.drawLine(cx - outer, cy, cx - inner, cy, paint);
        canvas.drawLine(cx + inner, cy, cx + outer, cy, paint);
        canvas.drawCircle(cx, cy, dp(2.6f), paint);
        canvas.restore();
    }

    private void drawCountdown(Canvas canvas) {
        if (countdown.isEmpty()) {
            return;
        }
        paint.setStyle(Paint.Style.FILL);
        paint.setTypeface(Typeface.create(Typeface.DEFAULT, Typeface.BOLD));
        paint.setTextSize(dp(84));
        paint.setTextAlign(Paint.Align.CENTER);
        paint.setColor(0xCC000000);
        float cx = getWidth() / 2f;
        float cy = getHeight() / 2f;
        Paint.FontMetrics fm = paint.getFontMetrics();
        float baseline = cy - (fm.ascent + fm.descent) / 2f;
        canvas.drawText(countdown, cx + dp(2), baseline + dp(2), paint);
        paint.setColor(0xFFFFFFFF);
        canvas.drawText(countdown, cx, baseline, paint);
        paint.setTextAlign(Paint.Align.LEFT);
        paint.setTypeface(Typeface.DEFAULT);
    }

    private int dp(float value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }
}
