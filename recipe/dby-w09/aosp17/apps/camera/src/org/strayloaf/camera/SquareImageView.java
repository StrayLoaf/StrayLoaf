// SPDX-License-Identifier: GPL-3.0-or-later

package org.strayloaf.camera;

import android.content.Context;
import android.util.AttributeSet;
import android.widget.ImageView;

final class SquareImageView extends ImageView {
    SquareImageView(Context context) {
        super(context);
        setScaleType(ScaleType.CENTER_CROP);
    }

    SquareImageView(Context context, AttributeSet attrs) {
        super(context, attrs);
        setScaleType(ScaleType.CENTER_CROP);
    }

    @Override
    protected void onMeasure(int widthMeasureSpec, int heightMeasureSpec) {
        super.onMeasure(widthMeasureSpec, widthMeasureSpec);
    }
}
