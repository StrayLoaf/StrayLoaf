// SPDX-License-Identifier: GPL-3.0-or-later
// 界面通用部件：dp 换算、主题颜色与卡片样式，两个 Activity 共用。

package org.strayloaf.dby.accessory;

import android.content.Context;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.widget.LinearLayout;
import android.widget.TextView;

final class Ui {
    private Ui() {}

    static int dp(Context context, float value) {
        return Math.round(value * context.getResources().getDisplayMetrics().density);
    }

    static int themeColor(Context context, int attr, int fallback) {
        TypedValue value = new TypedValue();
        if (context.getTheme().resolveAttribute(attr, value, true)) {
            if (value.resourceId != 0) {
                return context.getColor(value.resourceId);
            }
            return value.data;
        }
        return fallback;
    }

    static int backgroundColor(Context context) {
        return themeColor(context, android.R.attr.colorBackground, Color.BLACK);
    }

    static int cardColor(Context context) {
        return themeColor(context, android.R.attr.colorBackgroundFloating,
                backgroundColor(context));
    }

    static int primaryText(Context context) {
        return themeColor(context, android.R.attr.textColorPrimary, Color.WHITE);
    }

    static int secondaryText(Context context) {
        return themeColor(context, android.R.attr.textColorSecondary, Color.LTGRAY);
    }

    static int accentColor(Context context) {
        return themeColor(context, android.R.attr.colorAccent, Color.rgb(63, 111, 181));
    }

    static GradientDrawable cardBackground(Context context) {
        GradientDrawable drawable = new GradientDrawable();
        drawable.setColor(cardColor(context));
        drawable.setCornerRadius(dp(context, 14));
        drawable.setStroke(dp(context, 1), Color.argb(28, 128, 128, 128));
        return drawable;
    }

    static LinearLayout card(Context context) {
        LinearLayout card = new LinearLayout(context);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setBackground(cardBackground(context));
        int pad = dp(context, 16);
        card.setPadding(pad, pad, pad, pad);
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        params.bottomMargin = dp(context, 12);
        card.setLayoutParams(params);
        return card;
    }

    static TextView text(Context context, String value, float sp, int color, boolean bold) {
        TextView view = new TextView(context);
        view.setText(value);
        view.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        view.setTextColor(color);
        if (bold) {
            view.setTypeface(Typeface.DEFAULT_BOLD);
        }
        return view;
    }

    static TextView title(Context context, String value) {
        TextView view = text(context, value, 20, primaryText(context), true);
        view.setLayoutParams(new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT));
        return view;
    }

    static TextView sectionTitle(Context context, String value) {
        TextView view = text(context, value, 14, secondaryText(context), true);
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        params.topMargin = dp(context, 12);
        params.bottomMargin = dp(context, 8);
        view.setLayoutParams(params);
        return view;
    }

    static LinearLayout clickableRow(Context context, String title, String subtitle) {
        LinearLayout row = new LinearLayout(context);
        row.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(context, 12);
        row.setPadding(pad, pad, pad, pad);
        row.setBackground(cardBackground(context));
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        params.bottomMargin = dp(context, 8);
        row.setLayoutParams(params);

        TextView titleView = text(context, title, 16, primaryText(context), true);
        row.addView(titleView);
        TextView subtitleView = text(context, subtitle, 13, secondaryText(context), false);
        LinearLayout.LayoutParams subParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        subParams.topMargin = dp(context, 4);
        subtitleView.setLayoutParams(subParams);
        row.addView(subtitleView);
        return row;
    }

    static LinearLayout header(Context context, String title, View leftButton) {
        LinearLayout header = new LinearLayout(context);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setGravity(Gravity.CENTER_VERTICAL);
        header.setPadding(dp(context, 16), dp(context, 10), dp(context, 16), dp(context, 10));
        if (leftButton != null) {
            header.addView(leftButton);
        }
        TextView titleView = text(context, title, 22, primaryText(context), true);
        LinearLayout.LayoutParams titleParams = new LinearLayout.LayoutParams(
                0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
        if (leftButton != null) {
            titleParams.leftMargin = dp(context, 12);
        }
        titleView.setLayoutParams(titleParams);
        header.addView(titleView);
        return header;
    }
}
