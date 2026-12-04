package dev.strayloaf.touchtest;

import android.content.Context;
import android.hardware.input.InputManager;
import android.view.InputDevice;
import android.view.InputDevice.MotionRange;
import android.view.MotionEvent;

import java.util.ArrayList;
import java.util.List;

/** 枚举触摸类输入设备，并汇总应用层能读到的各轴范围。 */
final class TouchDevices {

    static final class Info {
        final int id;
        final String name;
        final String source;
        final String axes;

        Info(int id, String name, String source, String axes) {
            this.id = id;
            this.name = name;
            this.source = source;
            this.axes = axes;
        }
    }

    private TouchDevices() {
    }

    static List<Info> collect(Context context) {
        List<Info> result = new ArrayList<>();
        InputManager im = (InputManager) context.getSystemService(Context.INPUT_SERVICE);
        if (im == null) {
            return result;
        }
        for (int id : im.getInputDeviceIds()) {
            InputDevice dev = im.getInputDevice(id);
            if (dev == null) {
                continue;
            }
            int sources = dev.getSources();
            if ((sources & InputDevice.SOURCE_TOUCHSCREEN) == 0) {
                continue;
            }
            result.add(new Info(id, dev.getName(), sourceName(sources), axesOf(dev)));
        }
        return result;
    }

    private static String axesOf(InputDevice dev) {
        StringBuilder sb = new StringBuilder();
        appendAxis(sb, dev, MotionEvent.AXIS_X, "X");
        appendAxis(sb, dev, MotionEvent.AXIS_Y, "Y");
        appendAxis(sb, dev, MotionEvent.AXIS_PRESSURE, "P");
        appendAxis(sb, dev, MotionEvent.AXIS_TOUCH_MAJOR, "MJ");
        appendAxis(sb, dev, MotionEvent.AXIS_TOUCH_MINOR, "MN");
        appendAxis(sb, dev, MotionEvent.AXIS_SIZE, "SZ");
        appendAxis(sb, dev, MotionEvent.AXIS_ORIENTATION, "OR");
        return sb.length() == 0 ? "无轴范围" : sb.toString();
    }

    private static void appendAxis(StringBuilder sb, InputDevice dev, int axis, String label) {
        MotionRange range = dev.getMotionRange(axis);
        if (range == null) {
            return;
        }
        if (sb.length() > 0) {
            sb.append("  ");
        }
        sb.append(label).append(' ')
                .append(fmt(range.getMin())).append("..").append(fmt(range.getMax()));
    }

    private static String fmt(float v) {
        if (v == Math.round(v)) {
            return Long.toString(Math.round(v));
        }
        return String.format(java.util.Locale.US, "%.1f", v);
    }

    static String sourceName(int sources) {
        StringBuilder sb = new StringBuilder();
        if ((sources & InputDevice.SOURCE_TOUCHSCREEN) != 0) {
            sb.append("TOUCHSCREEN");
        }
        if ((sources & InputDevice.SOURCE_STYLUS) != 0) {
            sb.append(sb.length() > 0 ? "|" : "").append("STYLUS");
        }
        if ((sources & InputDevice.SOURCE_TOUCHPAD) != 0) {
            sb.append(sb.length() > 0 ? "|" : "").append("TOUCHPAD");
        }
        return sb.length() == 0 ? Integer.toHexString(sources) : sb.toString();
    }

    static String toolName(int tool) {
        switch (tool) {
            case android.view.MotionEvent.TOOL_TYPE_FINGER:
                return "手指";
            case android.view.MotionEvent.TOOL_TYPE_STYLUS:
                return "笔";
            case android.view.MotionEvent.TOOL_TYPE_ERASER:
                return "橡皮";
            case android.view.MotionEvent.TOOL_TYPE_MOUSE:
                return "鼠标";
            default:
                return "未知(" + tool + ")";
        }
    }
}
