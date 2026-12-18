// SPDX-License-Identifier: GPL-3.0-or-later
// 全部设置页：画幅、延时、水平参考、动态照片与 JPEG 质量。

package org.strayloaf.camera;

import android.app.Activity;
import android.graphics.Color;
import android.graphics.Typeface;
import android.os.Bundle;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.Switch;
import android.widget.TextView;

final class SettingsActivity extends Activity {
    private static final int COLOR_BG = 0xFF121212;
    private static final int COLOR_TEXT = 0xFFF2F2F2;
    private static final int COLOR_DIM = 0xFF9A9A9A;
    private static final int COLOR_ACCENT = 0xFFFFD54F;
    private static final int COLOR_CARD = 0xFF1D1D1D;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().setStatusBarColor(Color.TRANSPARENT);
        getWindow().setNavigationBarColor(Color.TRANSPARENT);

        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(COLOR_BG);

        ScrollView scroll = new ScrollView(this);
        scroll.setFillViewport(true);
        LinearLayout content = new LinearLayout(this);
        content.setOrientation(LinearLayout.VERTICAL);
        content.setPadding(dp(20), dp(72), dp(20), dp(32));
        scroll.addView(content, new ScrollView.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        root.addView(scroll, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        TextView title = new TextView(this);
        title.setText("设置");
        title.setTextColor(COLOR_TEXT);
        title.setTextSize(24);
        title.setTypeface(Typeface.DEFAULT, Typeface.BOLD);
        content.addView(title, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        addSection(content, "取景");

        Segmented aspect = new Segmented(
                new String[] { "4:3", "16:9", "1:1" }, Prefs.aspect(this));
        aspect.onChange = index -> Prefs.setAspect(this, index);
        addRow(content, "画幅", aspect);

        Segmented timer = new Segmented(
                new String[] { "关", "3 秒", "10 秒" },
                Prefs.timer(this) == 3 ? 1 : Prefs.timer(this) == 10 ? 2 : 0);
        timer.onChange = index -> Prefs.setTimer(this, index == 1 ? 3 : index == 2 ? 10 : 0);
        addRow(content, "延时快门", timer);

        Switch levelSwitch = makeSwitch(Prefs.level(this));
        levelSwitch.setOnCheckedChangeListener((button, checked) -> Prefs.setLevel(this, checked));
        addRow(content, "水平参考", levelSwitch);

        Switch motionSwitch = makeSwitch(Prefs.motion(this));
        motionSwitch.setOnCheckedChangeListener((button, checked) -> Prefs.setMotion(this, checked));
        addRow(content, "动态照片", motionSwitch);

        addSection(content, "图像");

        LinearLayout qualityBox = new LinearLayout(this);
        qualityBox.setOrientation(LinearLayout.VERTICAL);
        TextView qualityValue = new TextView(this);
        qualityValue.setTextColor(COLOR_TEXT);
        qualityValue.setTextSize(14);
        qualityValue.setText(String.valueOf(Prefs.quality(this)));
        SeekBar quality = new SeekBar(this);
        quality.setMax(30);
        quality.setProgress(Math.max(0, Math.min(30, Prefs.quality(this) - 70)));
        quality.setProgressTintList(android.content.res.ColorStateList.valueOf(COLOR_ACCENT));
        quality.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar seekBar, int progress, boolean fromUser) {
                int value = 70 + progress;
                qualityValue.setText(String.valueOf(value));
                Prefs.setQuality(SettingsActivity.this, value);
            }

            @Override
            public void onStartTrackingTouch(SeekBar seekBar) {}

            @Override
            public void onStopTrackingTouch(SeekBar seekBar) {}
        });
        qualityBox.addView(quality, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        qualityBox.addView(qualityValue, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        addRow(content, "JPEG 质量", qualityBox);

        IconButton back = new IconButton(this, Icons.BACK, "返回");
        FrameLayout.LayoutParams backLp = new FrameLayout.LayoutParams(dp(56), dp(56),
                Gravity.TOP | Gravity.START);
        backLp.setMargins(dp(8), dp(8), 0, 0);
        back.setOnClickListener(v -> finish());
        root.addView(back, backLp);

        setContentView(root);
    }

    private void addSection(LinearLayout parent, String name) {
        TextView section = new TextView(this);
        section.setText(name);
        section.setTextColor(COLOR_ACCENT);
        section.setTextSize(13);
        section.setPadding(dp(4), dp(22), dp(4), dp(6));
        parent.addView(section, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
    }

    private void addRow(LinearLayout parent, String label, View control) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setBackgroundColor(COLOR_CARD);
        row.setPadding(dp(16), dp(10), dp(12), dp(10));

        TextView text = new TextView(this);
        text.setText(label);
        text.setTextColor(COLOR_TEXT);
        text.setTextSize(16);
        LinearLayout.LayoutParams textLp = new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        row.addView(text, textLp);
        row.addView(control, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        LinearLayout.LayoutParams rowLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        rowLp.topMargin = dp(8);
        parent.addView(row, rowLp);
    }

    private Switch makeSwitch(boolean checked) {
        Switch view = new Switch(this);
        view.setChecked(checked);
        view.setThumbTintList(android.content.res.ColorStateList.valueOf(COLOR_ACCENT));
        view.setTrackTintList(android.content.res.ColorStateList.valueOf(0x55FFFFFF));
        return view;
    }

    private int dp(int value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }

    private final class Segmented extends LinearLayout {
        private final TextView[] items;
        private int selected;
        java.util.function.IntConsumer onChange;

        Segmented(String[] labels, int selected) {
            super(SettingsActivity.this);
            setOrientation(LinearLayout.HORIZONTAL);
            this.selected = selected;
            items = new TextView[labels.length];
            for (int i = 0; i < labels.length; i++) {
                final int index = i;
                TextView item = new TextView(SettingsActivity.this);
                item.setText(labels[i]);
                item.setTextSize(14);
                item.setGravity(Gravity.CENTER);
                item.setPadding(dp(12), dp(7), dp(12), dp(7));
                item.setOnClickListener(v -> select(index));
                items[i] = item;
                LayoutParams lp = new LayoutParams(
                        ViewGroup.LayoutParams.WRAP_CONTENT,
                        ViewGroup.LayoutParams.WRAP_CONTENT);
                lp.setMargins(dp(3), 0, dp(3), 0);
                addView(item, lp);
            }
            refresh();
        }

        private void select(int index) {
            if (index < 0 || index >= items.length) {
                return;
            }
            selected = index;
            refresh();
            if (onChange != null) {
                onChange.accept(index);
            }
        }

        private void refresh() {
            for (int i = 0; i < items.length; i++) {
                boolean active = i == selected;
                items[i].setTextColor(active ? Color.BLACK : COLOR_DIM);
                items[i].setTypeface(Typeface.DEFAULT, active ? Typeface.BOLD : Typeface.NORMAL);
                items[i].setBackgroundColor(active ? COLOR_ACCENT : 0x22FFFFFF);
            }
        }
    }
}
