// SPDX-License-Identifier: GPL-3.0-or-later
// 底部中央快门按钮：外环加内圆，按下时内圆缩小。

package org.strayloaf.camera;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.view.View;

final class ShutterButton extends View {
    private boolean busy;
    private final Paint ringPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint fillPaint = new Paint(Paint.ANTI_ALIAS_FLAG);

    ShutterButton(Context context) {
        super(context);
        setContentDescription("快门");
        setClickable(true);
        setFocusable(true);
    }

    void setBusy(boolean busy) {
        if (this.busy != busy) {
            this.busy = busy;
            invalidate();
        }
    }

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        float cx = getWidth() / 2f;
        float cy = getHeight() / 2f;
        float unit = Math.min(getWidth(), getHeight());
        float outer = unit * 0.42f;
        float inner = unit * (isPressed() ? 0.28f : 0.33f);

        ringPaint.setStyle(Paint.Style.STROKE);
        ringPaint.setStrokeWidth(unit * 0.06f);
        ringPaint.setColor(busy ? 0x80FFFFFF : 0xFFFFFFFF);
        canvas.drawCircle(cx, cy, outer, ringPaint);

        fillPaint.setStyle(Paint.Style.FILL);
        fillPaint.setColor(busy ? 0x80FFFFFF : 0xFFFFFFFF);
        canvas.drawCircle(cx, cy, inner, fillPaint);

        if (busy) {
            fillPaint.setStyle(Paint.Style.STROKE);
            fillPaint.setStrokeWidth(unit * 0.025f);
            fillPaint.setColor(0xFFFFD54F);
            canvas.drawCircle(cx, cy, outer * 0.82f, fillPaint);
        }
    }
}
