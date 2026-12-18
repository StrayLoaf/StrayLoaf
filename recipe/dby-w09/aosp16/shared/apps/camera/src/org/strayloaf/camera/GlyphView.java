// SPDX-License-Identifier: GPL-3.0-or-later
// 只绘制图标的静态视图，用于设置行与提示。

package org.strayloaf.camera;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.view.View;

final class GlyphView extends View {
    private final int kind;
    private int color;
    private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);

    GlyphView(Context context, int kind, int color) {
        super(context);
        this.kind = kind;
        this.color = color;
    }

    void setGlyphColor(int color) {
        if (this.color != color) {
            this.color = color;
            invalidate();
        }
    }

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        paint.setColor(color);
        float size = Math.min(getWidth(), getHeight()) * 0.68f;
        Icons.draw(canvas, kind, getWidth() / 2f, getHeight() / 2f, size, paint);
    }
}
