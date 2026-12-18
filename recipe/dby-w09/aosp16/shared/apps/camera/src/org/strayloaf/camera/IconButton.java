// SPDX-License-Identifier: GPL-3.0-or-later
// 透明底的图标按钮，按下时显示轻微圆形反馈。

package org.strayloaf.camera;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.view.View;

final class IconButton extends View {
    private int kind;
    private boolean active;
    private float iconScale = 0.56f;
    private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);

    IconButton(Context context, int kind, String description) {
        super(context);
        this.kind = kind;
        setContentDescription(description);
        setClickable(true);
        setFocusable(true);
    }

    void setKind(int kind) {
        if (this.kind != kind) {
            this.kind = kind;
            invalidate();
        }
    }

    void setActive(boolean active) {
        if (this.active != active) {
            this.active = active;
            invalidate();
        }
    }

    void setIconScale(float scale) {
        iconScale = scale;
        invalidate();
    }

    @Override
    protected void onMeasure(int widthMeasureSpec, int heightMeasureSpec) {
        setMeasuredDimension(
                MeasureSpec.getMode(widthMeasureSpec) == MeasureSpec.UNSPECIFIED
                        ? dp(56) : MeasureSpec.getSize(widthMeasureSpec),
                MeasureSpec.getMode(heightMeasureSpec) == MeasureSpec.UNSPECIFIED
                        ? dp(56) : MeasureSpec.getSize(heightMeasureSpec));
    }

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        float cx = getWidth() / 2f;
        float cy = getHeight() / 2f;
        if (isPressed()) {
            paint.setStyle(Paint.Style.FILL);
            paint.setColor(0x33FFFFFF);
            canvas.drawCircle(cx, cy, Math.min(getWidth(), getHeight()) * 0.42f, paint);
        }
        float color = active ? 0xFFFFD54F : isEnabled() ? 0xFFFFFFFF : 0x80FFFFFF;
        paint.setColor((int) color);
        float size = Math.min(getWidth(), getHeight()) * iconScale;
        Icons.draw(canvas, kind, cx, cy, size, paint);
    }

    private int dp(int value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }
}
