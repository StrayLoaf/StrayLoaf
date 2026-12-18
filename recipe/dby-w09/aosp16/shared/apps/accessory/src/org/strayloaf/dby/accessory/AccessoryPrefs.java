// SPDX-License-Identifier: GPL-3.0-or-later
// 应用配置持久化：接入提示开关与压力曲线预设选择。

package org.strayloaf.dby.accessory;

import android.content.Context;
import android.content.SharedPreferences;

final class AccessoryPrefs {
    static final String PRESET_LINEAR = "linear";
    static final String PRESET_SOFT = "soft";
    static final String PRESET_HARD = "hard";
    static final String[] PRESETS = {PRESET_LINEAR, PRESET_SOFT, PRESET_HARD};

    private static final String FILE = "accessory";
    private static final String KEY_ACCESS_NOTIFY = "access_notify";
    private static final String KEY_PRESSURE_PRESET = "pressure_preset";

    private AccessoryPrefs() {}

    private static SharedPreferences prefs(Context context) {
        return context.getSharedPreferences(FILE, Context.MODE_PRIVATE);
    }

    static boolean accessNotifyEnabled(Context context) {
        return prefs(context).getBoolean(KEY_ACCESS_NOTIFY, true);
    }

    static void setAccessNotifyEnabled(Context context, boolean enabled) {
        prefs(context).edit().putBoolean(KEY_ACCESS_NOTIFY, enabled).apply();
    }

    static String pressurePreset(Context context) {
        String preset = prefs(context).getString(KEY_PRESSURE_PRESET, PRESET_LINEAR);
        return preset == null ? PRESET_LINEAR : preset;
    }

    static void setPressurePreset(Context context, String preset) {
        prefs(context).edit().putString(KEY_PRESSURE_PRESET, preset).apply();
    }

    static String presetLabel(String preset) {
        return switch (preset) {
            case PRESET_SOFT -> "轻柔（低压力更灵敏）";
            case PRESET_HARD -> "硬朗（高压力更稳定）";
            default -> "线性（默认）";
        };
    }
}
