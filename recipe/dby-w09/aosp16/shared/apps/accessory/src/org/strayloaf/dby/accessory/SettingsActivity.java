// SPDX-License-Identifier: GPL-3.0-or-later
// 配件设置页：接入提示开关、压力曲线预设与键盘映射骨架。

package org.strayloaf.dby.accessory;

import android.app.Activity;
import android.app.AlertDialog;
import android.graphics.Insets;
import android.os.Bundle;
import android.view.Gravity;
import android.view.View;
import android.view.WindowInsets;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.Switch;
import android.widget.TextView;

public class SettingsActivity extends Activity {
    private TextView pressureSummary;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setContentView(buildUi());
    }

    private View buildUi() {
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(Ui.backgroundColor(this));
        root.setOnApplyWindowInsetsListener((view, insets) -> {
            Insets bars = insets.getInsets(
                    WindowInsets.Type.systemBars()
                            | WindowInsets.Type.displayCutout()
                            | WindowInsets.Type.ime());
            view.setPadding(bars.left, bars.top, bars.right, bars.bottom);
            return WindowInsets.CONSUMED;
        });

        LinearLayout header = new LinearLayout(this);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setGravity(Gravity.CENTER_VERTICAL);
        int headerPadH = Ui.dp(this, 20);
        int headerPadV = Ui.dp(this, 12);
        header.setPadding(headerPadH, headerPadV, headerPadH, headerPadV);

        Button backButton = new Button(this);
        backButton.setText("返回");
        backButton.setOnClickListener(v -> finish());
        header.addView(backButton);

        TextView title = Ui.text(this, "配件设置", 22, Ui.primaryText(this), true);
        LinearLayout.LayoutParams titleParams = new LinearLayout.LayoutParams(
                0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
        titleParams.leftMargin = Ui.dp(this, 12);
        header.addView(title, titleParams);
        root.addView(header);

        ScrollView scroll = new ScrollView(this);
        scroll.setFillViewport(true);
        LinearLayout.LayoutParams scrollParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f);
        root.addView(scroll, scrollParams);

        LinearLayout content = new LinearLayout(this);
        content.setOrientation(LinearLayout.VERTICAL);
        int padH = Ui.dp(this, 16);
        content.setPadding(padH, 0, padH, Ui.dp(this, 24));
        scroll.addView(content, new ScrollView.LayoutParams(
                ScrollView.LayoutParams.MATCH_PARENT, ScrollView.LayoutParams.WRAP_CONTENT));

        content.addView(Ui.sectionTitle(this, "提示"));
        content.addView(buildAccessNotifyCard());

        content.addView(Ui.sectionTitle(this, "输入"));
        content.addView(buildPressureCard());
        content.addView(buildKeyboardCard());
        return root;
    }

    private View buildAccessNotifyCard() {
        LinearLayout card = Ui.card(this);
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);

        LinearLayout labels = new LinearLayout(this);
        labels.setOrientation(LinearLayout.VERTICAL);
        labels.addView(Ui.text(this, "配件接入提示", 16, Ui.primaryText(this), true));
        TextView subtitle = Ui.text(
                this,
                "配件吸附并完成无线握手后显示通知与电量。",
                13,
                Ui.secondaryText(this),
                false);
        LinearLayout.LayoutParams subParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        subParams.topMargin = Ui.dp(this, 4);
        labels.addView(subtitle, subParams);
        row.addView(labels, new LinearLayout.LayoutParams(
                0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f));

        Switch toggle = new Switch(this);
        toggle.setChecked(AccessoryPrefs.accessNotifyEnabled(this));
        toggle.setOnCheckedChangeListener((buttonView, isChecked) ->
                AccessoryPrefs.setAccessNotifyEnabled(this, isChecked));
        row.addView(toggle);
        card.addView(row);
        return card;
    }

    private View buildPressureCard() {
        String preset = AccessoryPrefs.pressurePreset(this);
        pressureSummary = Ui.text(this, pressureSummaryText(preset), 13, Ui.secondaryText(this), false);
        LinearLayout.LayoutParams subParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        subParams.topMargin = Ui.dp(this, 4);
        pressureSummary.setLayoutParams(subParams);

        LinearLayout card = Ui.card(this);
        card.addView(Ui.text(this, "压力曲线", 16, Ui.primaryText(this), true));
        card.addView(pressureSummary);
        card.setOnClickListener(v -> showPressurePresetDialog());
        return card;
    }

    private View buildKeyboardCard() {
        LinearLayout card = Ui.card(this);
        card.addView(Ui.text(this, "键盘映射", 16, Ui.primaryText(this), true));
        TextView subtitle = Ui.text(
                this,
                "系统静态映射（Generic）· 专用 .kl/.kcm 随键盘改键阶段接入。",
                13,
                Ui.secondaryText(this),
                false);
        LinearLayout.LayoutParams subParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        subParams.topMargin = Ui.dp(this, 4);
        card.addView(subtitle, subParams);
        card.setOnClickListener(v -> new AlertDialog.Builder(this)
                .setTitle("键盘映射")
                .setMessage("当前按键映射由 /vendor/usr/keylayout 与 /keychars 下的静态文件提供；自定义改键在后续阶段保存到此处并在输入层生效。")
                .setPositiveButton("确定", null)
                .show());
        return card;
    }

    private String pressureSummaryText(String preset) {
        return "当前：" + AccessoryPrefs.presetLabel(preset)
                + " · 内核 LUT 下发随压力曲线阶段接入。";
    }

    private void showPressurePresetDialog() {
        String[] labels = new String[AccessoryPrefs.PRESETS.length];
        int checked = 0;
        String current = AccessoryPrefs.pressurePreset(this);
        for (int i = 0; i < AccessoryPrefs.PRESETS.length; i++) {
            String preset = AccessoryPrefs.PRESETS[i];
            labels[i] = AccessoryPrefs.presetLabel(preset);
            if (preset.equals(current)) {
                checked = i;
            }
        }
        new AlertDialog.Builder(this)
                .setTitle("压力曲线预设")
                .setSingleChoiceItems(labels, checked, (dialog, which) -> {
                    String selected = AccessoryPrefs.PRESETS[which];
                    AccessoryPrefs.setPressurePreset(this, selected);
                    pressureSummary.setText(pressureSummaryText(selected));
                    dialog.dismiss();
                })
                .setNegativeButton("取消", null)
                .show();
    }
}
