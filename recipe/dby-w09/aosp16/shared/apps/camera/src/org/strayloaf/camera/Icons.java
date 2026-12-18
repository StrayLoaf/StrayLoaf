// SPDX-License-Identifier: GPL-3.0-or-later
// 线条图标统一用 Canvas 绘制，避免引入资源与图标依赖。

package org.strayloaf.camera;

import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RectF;

final class Icons {
    static final int FLASH_OFF = 1;
    static final int FLASH_AUTO = 2;
    static final int FLASH_ON = 3;
    static final int MOTION = 4;
    static final int SLIDERS = 5;
    static final int GALLERY = 6;
    static final int SWITCH = 7;
    static final int BACK = 8;
    static final int TRASH = 9;
    static final int GEAR = 10;
    static final int ASPECT = 11;
    static final int TIMER = 12;
    static final int LEVEL = 13;
    static final int CHEVRON = 14;

    private Icons() {}

    static void draw(Canvas canvas, int kind, float cx, float cy, float s, Paint paint) {
        float h = s * 0.5f;
        paint.setStyle(Paint.Style.STROKE);
        paint.setStrokeCap(Paint.Cap.ROUND);
        paint.setStrokeJoin(Paint.Join.ROUND);
        paint.setStrokeWidth(Math.max(1.6f, s * 0.075f));

        switch (kind) {
        case FLASH_OFF:
            drawBoltPath(canvas, cx, cy, h, paint, false);
            paint.setStrokeWidth(Math.max(1.8f, s * 0.085f));
            canvas.drawLine(cx - h * 0.72f, cy - h * 0.72f, cx + h * 0.72f, cy + h * 0.72f, paint);
            break;
        case FLASH_AUTO:
            drawBoltPath(canvas, cx, cy, h, paint, false);
            break;
        case FLASH_ON:
            drawBoltPath(canvas, cx, cy, h, paint, true);
            break;
        case MOTION:
            canvas.drawCircle(cx, cy, h * 0.84f, paint);
            Path play = new Path();
            play.moveTo(cx - h * 0.24f, cy - h * 0.42f);
            play.lineTo(cx + h * 0.45f, cy);
            play.lineTo(cx - h * 0.24f, cy + h * 0.42f);
            play.close();
            paint.setStyle(Paint.Style.FILL);
            canvas.drawPath(play, paint);
            break;
        case SLIDERS:
            for (int i = -1; i <= 1; i++) {
                float y = cy + i * h * 0.50f;
                canvas.drawLine(cx - h * 0.75f, y, cx + h * 0.75f, y, paint);
                float knob = cx + (i == -1 ? -h * 0.28f : i == 0 ? h * 0.25f : -h * 0.08f);
                paint.setStyle(Paint.Style.FILL);
                canvas.drawCircle(knob, y, h * 0.115f, paint);
                paint.setStyle(Paint.Style.STROKE);
            }
            break;
        case GALLERY: {
            RectF r = new RectF(cx - h * 0.82f, cy - h * 0.68f, cx + h * 0.82f, cy + h * 0.68f);
            canvas.drawRoundRect(r, h * 0.20f, h * 0.20f, paint);
            paint.setStyle(Paint.Style.FILL);
            canvas.drawCircle(cx - h * 0.34f, cy - h * 0.25f, h * 0.13f, paint);
            paint.setStyle(Paint.Style.STROKE);
            Path mountain = new Path();
            mountain.moveTo(cx - h * 0.66f, cy + h * 0.45f);
            mountain.lineTo(cx - h * 0.12f, cy - h * 0.08f);
            mountain.lineTo(cx + h * 0.16f, cy + h * 0.22f);
            mountain.lineTo(cx + h * 0.38f, cy + h * 0.04f);
            mountain.lineTo(cx + h * 0.66f, cy + h * 0.45f);
            canvas.drawPath(mountain, paint);
            break;
        }
        case SWITCH: {
            RectF r = new RectF(cx - h * 0.78f, cy - h * 0.58f, cx + h * 0.78f, cy + h * 0.58f);
            canvas.drawRoundRect(r, h * 0.22f, h * 0.22f, paint);
            float y1 = cy - h * 0.18f;
            canvas.drawLine(cx - h * 0.42f, y1, cx + h * 0.32f, y1, paint);
            Path a1 = new Path();
            a1.moveTo(cx + h * 0.15f, y1 - h * 0.20f);
            a1.lineTo(cx + h * 0.36f, y1);
            a1.lineTo(cx + h * 0.15f, y1 + h * 0.20f);
            canvas.drawPath(a1, paint);
            float y2 = cy + h * 0.18f;
            canvas.drawLine(cx - h * 0.32f, y2, cx + h * 0.42f, y2, paint);
            Path a2 = new Path();
            a2.moveTo(cx - h * 0.15f, y2 - h * 0.20f);
            a2.lineTo(cx - h * 0.36f, y2);
            a2.lineTo(cx - h * 0.15f, y2 + h * 0.20f);
            canvas.drawPath(a2, paint);
            break;
        }
        case BACK:
            canvas.drawLine(cx - h * 0.36f, cy - h * 0.62f, cx - h * 0.86f, cy, paint);
            canvas.drawLine(cx - h * 0.86f, cy, cx - h * 0.36f, cy + h * 0.62f, paint);
            break;
        case TRASH:
            canvas.drawLine(cx - h * 0.68f, cy - h * 0.38f, cx + h * 0.68f, cy - h * 0.38f, paint);
            canvas.drawLine(cx - h * 0.24f, cy - h * 0.38f, cx - h * 0.20f, cy - h * 0.66f, paint);
            canvas.drawLine(cx - h * 0.20f, cy - h * 0.66f, cx + h * 0.20f, cy - h * 0.66f, paint);
            canvas.drawLine(cx + h * 0.20f, cy - h * 0.66f, cx + h * 0.24f, cy - h * 0.38f, paint);
            canvas.drawLine(cx - h * 0.48f, cy - h * 0.28f, cx - h * 0.38f, cy + h * 0.66f, paint);
            canvas.drawLine(cx + h * 0.48f, cy - h * 0.28f, cx + h * 0.38f, cy + h * 0.66f, paint);
            canvas.drawLine(cx - h * 0.38f, cy + h * 0.66f, cx + h * 0.38f, cy + h * 0.66f, paint);
            canvas.drawLine(cx - h * 0.12f, cy + h * 0.08f, cx - h * 0.12f, cy + h * 0.42f, paint);
            canvas.drawLine(cx + h * 0.12f, cy + h * 0.08f, cx + h * 0.12f, cy + h * 0.42f, paint);
            break;
        case GEAR:
            canvas.drawCircle(cx, cy, h * 0.30f, paint);
            canvas.drawCircle(cx, cy, h * 0.72f, paint);
            for (int i = 0; i < 8; i++) {
                double a = i * Math.PI / 4.0;
                float r1 = h * 0.72f;
                float r2 = h * 0.95f;
                canvas.drawLine(cx + (float) Math.cos(a) * r1, cy + (float) Math.sin(a) * r1,
                        cx + (float) Math.cos(a) * r2, cy + (float) Math.sin(a) * r2, paint);
            }
            break;
        case ASPECT: {
            RectF r = new RectF(cx - h * 0.78f, cy - h * 0.58f, cx + h * 0.78f, cy + h * 0.58f);
            canvas.drawRoundRect(r, h * 0.12f, h * 0.12f, paint);
            canvas.drawLine(cx - h * 0.48f, cy - h * 0.18f, cx - h * 0.48f, cy + h * 0.18f, paint);
            canvas.drawLine(cx + h * 0.48f, cy - h * 0.18f, cx + h * 0.48f, cy + h * 0.18f, paint);
            break;
        }
        case TIMER:
            canvas.drawCircle(cx, cy, h * 0.82f, paint);
            canvas.drawLine(cx - h * 0.26f, cy - h * 0.94f, cx + h * 0.26f, cy - h * 0.94f, paint);
            canvas.drawLine(cx, cy, cx, cy - h * 0.48f, paint);
            canvas.drawLine(cx, cy, cx + h * 0.34f, cy + h * 0.12f, paint);
            break;
        case LEVEL:
            canvas.drawLine(cx - h * 0.92f, cy, cx - h * 0.18f, cy, paint);
            canvas.drawLine(cx + h * 0.18f, cy, cx + h * 0.92f, cy, paint);
            canvas.drawCircle(cx, cy, h * 0.28f, paint);
            canvas.drawCircle(cx, cy, h * 0.08f, paint);
            break;
        case CHEVRON:
            canvas.drawLine(cx - h * 0.22f, cy - h * 0.48f, cx + h * 0.24f, cy, paint);
            canvas.drawLine(cx + h * 0.24f, cy, cx - h * 0.22f, cy + h * 0.48f, paint);
            break;
        default:
            break;
        }
    }

    private static void drawBoltPath(Canvas canvas, float cx, float cy, float h, Paint paint,
                                     boolean filled) {
        Path bolt = new Path();
        bolt.moveTo(cx + h * 0.12f, cy - h * 0.92f);
        bolt.lineTo(cx - h * 0.48f, cy + h * 0.06f);
        bolt.lineTo(cx - h * 0.02f, cy + h * 0.06f);
        bolt.lineTo(cx - h * 0.14f, cy + h * 0.92f);
        bolt.lineTo(cx + h * 0.50f, cy - h * 0.12f);
        bolt.lineTo(cx + h * 0.03f, cy - h * 0.12f);
        bolt.close();
        if (filled) {
            paint.setStyle(Paint.Style.FILL);
            canvas.drawPath(bolt, paint);
            paint.setStyle(Paint.Style.STROKE);
        } else {
            canvas.drawPath(bolt, paint);
        }
    }
}
