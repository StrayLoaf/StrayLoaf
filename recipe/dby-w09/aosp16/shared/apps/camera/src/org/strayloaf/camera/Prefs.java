// SPDX-License-Identifier: GPL-3.0-or-later
// 相机应用共享偏好与常量。

package org.strayloaf.camera;

import android.content.Context;
import android.content.SharedPreferences;

final class Prefs {
    static final int ASPECT_4_3 = 0;
    static final int ASPECT_16_9 = 1;
    static final int ASPECT_1_1 = 2;

    static final int FLASH_OFF = 0;
    static final int FLASH_AUTO = 1;
    static final int FLASH_ON = 2;

    private static final String NAME = "camera";
    private static final String KEY_ASPECT = "aspect";
    private static final String KEY_TIMER = "timer";
    private static final String KEY_LEVEL = "level";
    private static final String KEY_MOTION = "motion";
    private static final String KEY_FLASH = "flash";
    private static final String KEY_QUALITY = "quality";

    private Prefs() {}

    private static SharedPreferences prefs(Context context) {
        return context.getSharedPreferences(NAME, Context.MODE_PRIVATE);
    }

    static int aspect(Context context) {
        return prefs(context).getInt(KEY_ASPECT, ASPECT_4_3);
    }

    static void setAspect(Context context, int value) {
        prefs(context).edit().putInt(KEY_ASPECT, value).apply();
    }

    static int timer(Context context) {
        return prefs(context).getInt(KEY_TIMER, 0);
    }

    static void setTimer(Context context, int value) {
        prefs(context).edit().putInt(KEY_TIMER, value).apply();
    }

    static boolean level(Context context) {
        return prefs(context).getBoolean(KEY_LEVEL, false);
    }

    static void setLevel(Context context, boolean value) {
        prefs(context).edit().putBoolean(KEY_LEVEL, value).apply();
    }

    static boolean motion(Context context) {
        return prefs(context).getBoolean(KEY_MOTION, false);
    }

    static void setMotion(Context context, boolean value) {
        prefs(context).edit().putBoolean(KEY_MOTION, value).apply();
    }

    static int flash(Context context) {
        return prefs(context).getInt(KEY_FLASH, FLASH_OFF);
    }

    static void setFlash(Context context, int value) {
        prefs(context).edit().putInt(KEY_FLASH, value).apply();
    }

    static int quality(Context context) {
        return prefs(context).getInt(KEY_QUALITY, 92);
    }

    static void setQuality(Context context, int value) {
        prefs(context).edit().putInt(KEY_QUALITY, value).apply();
    }
}
