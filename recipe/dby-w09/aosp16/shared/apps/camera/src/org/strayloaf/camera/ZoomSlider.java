// SPDX-License-Identifier: GPL-3.0-or-later
// 取景框与底栏之间的缩放滑杆，数值仅在手势期间显示。

package org.strayloaf.camera;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.RectF;
import android.view.MotionEvent;
import android.view.View;

final class ZoomSlider extends View {
    interface Listener {
        void onZoom(float zoom);
    }

    private static final float MIN_ZOOM = 1.0f;
    private static final float MAX_ZOOM = 4.0f;

    private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF bubble = new RectF();
    private float progress = 0f;
    private boolean showValue;
    private boolean dragging;
    private Listener listener;
    private final Runnable hideValue = new Runnable() {
        @Override
        public void run() {
            showValue = false;
            invalidate();
        }
    };

    ZoomSlider(Context context) {
        super(context);
        setContentDescription("缩放");
        setClickable(true);
    }

    void setListener(Listener listener) {
        this.listener = listener;
    }

    void setZoom(float zoom) {
        float clamped = Math.max(MIN_ZOOM, Math.min(MAX_ZOOM, zoom));
        progress = (clamped - MIN_ZOOM) / (MAX_ZOOM - MIN_ZOOM);
        invalidate();
    }

    float getZoom() {
        return MIN_ZOOM + progress * (MAX_ZOOM - MIN_ZOOM);
    }

    @Override
    protected void onMeasure(int widthMeasureSpec, int heightMeasureSpec) {
        int width = MeasureSpec.getSize(widthMeasureSpec);
        if (width <= 0) {
            width = dp(240);
        }
        setMeasuredDimension(width, dp(52));
    }

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        float pad = dp(18);
        float cy = getHeight() - dp(18);
        float x0 = pad;
        float x1 = getWidth() - pad;
        float x = x0 + (x1 - x0) * progress;

        paint.setStyle(Paint.Style.STROKE);
        paint.setStrokeCap(Paint.Cap.ROUND);
        paint.setStrokeWidth(dp(3));
        paint.setColor(0x55FFFFFF);
        canvas.drawLine(x0, cy, x1, cy, paint);
        paint.setColor(0xE6FFFFFF);
        canvas.drawLine(x0, cy, x, cy, paint);

        paint.setStyle(Paint.Style.FILL);
        paint.setColor(0xFFFFFFFF);
        canvas.drawCircle(x, cy, dp(7), paint);

        for (int i = 0; i <= 4; i++) {
            float tx = x0 + (x1 - x0) * i / 4f;
            paint.setColor(i == 0 ? 0xCCFFFFFF : 0x66FFFFFF);
            canvas.drawCircle(tx, cy + dp(12), dpf(1.3f), paint);
        }

        if (showValue) {
            String text = String.format(java.util.Locale.US, "%.1f×", getZoom());
            paint.setTextSize(dp(13));
            paint.setColor(0xFFFFFFFF);
            float tw = paint.measureText(text);
            float bw = tw + dp(14);
            float bh = dp(24);
            float bx = Math.max(dp(4), Math.min(getWidth() - bw - dp(4), x - bw / 2f));
            bubble.set(bx, 0, bx + bw, bh);
            paint.setStyle(Paint.Style.FILL);
            paint.setColor(0xCC1A1A1A);
            canvas.drawRoundRect(bubble, bh / 2f, bh / 2f, paint);
            paint.setColor(0xFFFFFFFF);
            paint.setTextAlign(Paint.Align.CENTER);
            Paint.FontMetrics fm = paint.getFontMetrics();
            float ty = bubble.centerY() - (fm.ascent + fm.descent) / 2f;
            canvas.drawText(text, bubble.centerX(), ty, paint);
            paint.setTextAlign(Paint.Align.LEFT);
        }
    }

    @Override
    public boolean onTouchEvent(MotionEvent event) {
        switch (event.getActionMasked()) {
        case MotionEvent.ACTION_DOWN:
            dragging = true;
            showValue = true;
            removeCallbacks(hideValue);
            getParent().requestDisallowInterceptTouchEvent(true);
            update(event.getX());
            return true;
        case MotionEvent.ACTION_MOVE:
            if (dragging) {
                update(event.getX());
            }
            return true;
        case MotionEvent.ACTION_UP:
        case MotionEvent.ACTION_CANCEL:
            dragging = false;
            postDelayed(hideValue, 900);
            return true;
        default:
            return super.onTouchEvent(event);
        }
    }

    private void update(float x) {
        float pad = dp(18);
        float x0 = pad;
        float x1 = getWidth() - pad;
        float p = (x - x0) / (x1 - x0);
        progress = Math.max(0f, Math.min(1f, p));
        showValue = true;
        invalidate();
        if (listener != null) {
            listener.onZoom(getZoom());
        }
    }

    private int dp(int value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }

    private float dpf(float value) {
        return value * getResources().getDisplayMetrics().density;
    }
}
