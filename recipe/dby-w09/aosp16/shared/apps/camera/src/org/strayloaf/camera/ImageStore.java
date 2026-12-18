// SPDX-License-Identifier: GPL-3.0-or-later
// 照片目录、JPEG 方向处理、画幅裁剪与缩放裁剪。

package org.strayloaf.camera;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Matrix;
import android.media.ExifInterface;
import android.os.Environment;
import android.util.Log;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Comparator;
import java.util.Date;
import java.util.List;
import java.util.Locale;

final class ImageStore {
    private ImageStore() {}

    static File picturesDir(Context context) {
        File dir = new File(context.getExternalFilesDir(Environment.DIRECTORY_PICTURES), "Camera");
        if (!dir.exists()) {
            dir.mkdirs();
        }
        return dir;
    }

    static List<File> listPhotos(Context context) {
        File dir = picturesDir(context);
        File[] files = dir.listFiles((d, name) -> name.toLowerCase(Locale.US).endsWith(".jpg"));
        List<File> result = new ArrayList<>();
        if (files != null) {
            result.addAll(Arrays.asList(files));
            result.sort(Comparator.comparingLong(File::lastModified).reversed());
        }
        return result;
    }

    static File latestPhoto(Context context) {
        List<File> files = listPhotos(context);
        return files.isEmpty() ? null : files.get(0);
    }

    private static Matrix exifMatrix(int orientation) {
        Matrix matrix = new Matrix();
        switch (orientation) {
        case ExifInterface.ORIENTATION_FLIP_HORIZONTAL:
            matrix.setScale(-1, 1);
            break;
        case ExifInterface.ORIENTATION_ROTATE_180:
            matrix.setRotate(180);
            break;
        case ExifInterface.ORIENTATION_FLIP_VERTICAL:
            matrix.setScale(1, -1);
            break;
        case ExifInterface.ORIENTATION_TRANSPOSE:
            matrix.setRotate(90);
            matrix.postScale(-1, 1);
            break;
        case ExifInterface.ORIENTATION_ROTATE_90:
            matrix.setRotate(90);
            break;
        case ExifInterface.ORIENTATION_TRANSVERSE:
            matrix.setRotate(270);
            matrix.postScale(-1, 1);
            break;
        case ExifInterface.ORIENTATION_ROTATE_270:
            matrix.setRotate(270);
            break;
        default:
            matrix.reset();
            break;
        }
        return matrix;
    }

    static Bitmap orient(Bitmap bitmap, int orientation) {
        if (bitmap == null) {
            return null;
        }
        switch (orientation) {
        case ExifInterface.ORIENTATION_NORMAL:
        case ExifInterface.ORIENTATION_UNDEFINED:
            return bitmap;
        default:
            Matrix matrix = exifMatrix(orientation);
            Bitmap rotated = Bitmap.createBitmap(bitmap, 0, 0, bitmap.getWidth(),
                    bitmap.getHeight(), matrix, true);
            if (rotated != bitmap) {
                bitmap.recycle();
            }
            return rotated;
        }
    }

    static Bitmap loadBitmap(File file, int maxDim) {
        BitmapFactory.Options bounds = new BitmapFactory.Options();
        bounds.inJustDecodeBounds = true;
        BitmapFactory.decodeFile(file.getAbsolutePath(), bounds);
        if (bounds.outWidth <= 0 || bounds.outHeight <= 0) {
            return null;
        }
        int sample = 1;
        int longest = Math.max(bounds.outWidth, bounds.outHeight);
        while (longest / (sample * 2) >= maxDim) {
            sample *= 2;
        }
        BitmapFactory.Options options = new BitmapFactory.Options();
        options.inSampleSize = sample;
        Bitmap bitmap = BitmapFactory.decodeFile(file.getAbsolutePath(), options);
        if (bitmap == null) {
            return null;
        }
        try {
            ExifInterface exif = new ExifInterface(file.getAbsolutePath());
            int orientation = exif.getAttributeInt(ExifInterface.TAG_ORIENTATION,
                    ExifInterface.ORIENTATION_NORMAL);
            bitmap = orient(bitmap, orientation);
        } catch (IOException ignored) {
            // 缺少 EXIF 时按正常方向显示
        }
        return bitmap;
    }

    static Bitmap loadRawBitmap(byte[] data) {
        return BitmapFactory.decodeByteArray(data, 0, data.length);
    }

    static int readExifOrientation(byte[] data) {
        try {
            ExifInterface exif = new ExifInterface(new ByteArrayInputStream(data));
            return exif.getAttributeInt(ExifInterface.TAG_ORIENTATION,
                    ExifInterface.ORIENTATION_NORMAL);
        } catch (IOException e) {
            return ExifInterface.ORIENTATION_NORMAL;
        }
    }

    static float aspectValue(int aspect) {
        switch (aspect) {
        case Prefs.ASPECT_16_9:
            return 16f / 9f;
        case Prefs.ASPECT_1_1:
            return 1f;
        default:
            return 4f / 3f;
        }
    }

    static Bitmap cropAspect(Bitmap source, float targetAspect) {
        int w = source.getWidth();
        int h = source.getHeight();
        float current = (float) w / h;
        int cw = w;
        int ch = h;
        if (current > targetAspect + 0.001f) {
            cw = Math.round(h * targetAspect);
        } else if (current < targetAspect - 0.001f) {
            ch = Math.round(w / targetAspect);
        }
        return cropCenter(source, cw, ch);
    }

    static Bitmap cropZoom(Bitmap source, float zoom) {
        if (zoom <= 1.001f) {
            return source;
        }
        int w = source.getWidth();
        int h = source.getHeight();
        int cw = Math.max(2, Math.round(w / zoom));
        int ch = Math.max(2, Math.round(h / zoom));
        cw &= ~1;
        ch &= ~1;
        return cropCenter(source, cw, ch);
    }

    private static Bitmap cropCenter(Bitmap source, int cw, int ch) {
        int w = source.getWidth();
        int h = source.getHeight();
        cw = Math.max(2, Math.min(w, cw));
        ch = Math.max(2, Math.min(h, ch));
        if (cw == w && ch == h) {
            return source;
        }
        int x = (w - cw) / 2;
        int y = (h - ch) / 2;
        Bitmap cropped = Bitmap.createBitmap(source, x, y, cw, ch);
        if (cropped != source) {
            source.recycle();
        }
        return cropped;
    }

    static File saveJpeg(Context context, byte[] data, float zoom, int aspect, int quality)
            throws IOException {
        Log.d("StrayCamera", "raw jpeg len=" + data.length + " orientation="
                + readExifOrientation(data));
        try (FileOutputStream raw = new FileOutputStream(
                new File(picturesDir(context), "raw_debug.jpg"))) {
            raw.write(data);
        }
        Bitmap bitmap = loadRawBitmap(data);
        if (bitmap == null) {
            throw new IOException("无法解码 JPEG");
        }
        Log.d("StrayCamera", "decoded " + bitmap.getWidth() + "x" + bitmap.getHeight());
        int orientation = readExifOrientation(data);
        bitmap = orient(bitmap, orientation);
        Log.d("StrayCamera", "oriented " + bitmap.getWidth() + "x" + bitmap.getHeight());
        bitmap = cropAspect(bitmap, aspectValue(aspect));
        bitmap = cropZoom(bitmap, zoom);
        Log.d("StrayCamera", "final " + bitmap.getWidth() + "x" + bitmap.getHeight());

        ByteArrayOutputStream out = new ByteArrayOutputStream();
        if (!bitmap.compress(Bitmap.CompressFormat.JPEG, quality, out)) {
            bitmap.recycle();
            throw new IOException("JPEG 编码失败");
        }
        bitmap.recycle();
        byte[] jpeg = out.toByteArray();

        String name = "IMG_" + new SimpleDateFormat("yyyyMMdd_HHmmss_SSS", Locale.US)
                .format(new Date()) + ".jpg";
        File file = new File(picturesDir(context), name);
        try (FileOutputStream stream = new FileOutputStream(file)) {
            stream.write(jpeg);
        }
        return file;
    }
}
