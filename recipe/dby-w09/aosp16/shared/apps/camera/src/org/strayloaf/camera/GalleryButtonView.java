// SPDX-License-Identifier: GPL-3.0-or-later
// 左下角相册入口：显示最新照片缩略图，没有照片时绘制相册图标。

package org.strayloaf.camera;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RectF;
import android.view.View;

final class GalleryButtonView extends View {
    private Bitmap thumbnail;
    private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Path clip = new Path();

    GalleryButtonView(Context context) {
        super(context);
        setContentDescription("相册");
        setClickable(true);
        setFocusable(true);
    }

    void setThumbnail(Bitmap bitmap) {
        thumbnail = bitmap;
        invalidate();
    }

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        float w = getWidth();
        float h = getHeight();
        float size = Math.min(w, h) * 0.72f;
        float left = (w - size) / 2f;
        float top = (h - size) / 2f;
        RectF rect = new RectF(left, top, left + size, top + size);
        float radius = size * 0.18f;

        if (isPressed()) {
            paint.setStyle(Paint.Style.FILL);
            paint.setColor(0x33FFFFFF);
            canvas.drawCircle(w / 2f, h / 2f, Math.min(w, h) * 0.44f, paint);
        }

        clip.reset();
        clip.addRoundRect(rect, radius, radius, Path.Direction.CW);
        canvas.save();
        canvas.clipPath(clip);
        if (thumbnail != null && !thumbnail.isRecycled()) {
            paint.setStyle(Paint.Style.FILL);
            paint.setColor(0xFF222222);
            canvas.drawRect(rect, paint);
            float scale = Math.max(size / thumbnail.getWidth(), size / thumbnail.getHeight());
            float dw = thumbnail.getWidth() * scale;
            float dh = thumbnail.getHeight() * scale;
            float dx = rect.centerX() - dw / 2f;
            float dy = rect.centerY() - dh / 2f;
            canvas.drawBitmap(thumbnail, null,
                    new RectF(dx, dy, dx + dw, dy + dh), paint);
        } else {
            paint.setColor(0xFFFFFFFF);
            Icons.draw(canvas, Icons.GALLERY, rect.centerX(), rect.centerY(),
                    size * 0.68f, paint);
        }
        canvas.restore();

        paint.setStyle(Paint.Style.STROKE);
        paint.setStrokeWidth(dp(2));
        paint.setColor(0xE6FFFFFF);
        canvas.drawRoundRect(rect, radius, radius, paint);
    }

    private int dp(int value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }
}
