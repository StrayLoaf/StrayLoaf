// SPDX-License-Identifier: GPL-3.0-or-later
package dev.strayloaf.videoprobe;

import android.media.MediaCodecInfo;
import android.media.MediaCodecList;
import android.os.Build;
import android.util.Range;

import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/** 解码器目录与能力展开：列出候选并标注硬件与软件，展开尺寸、对齐、档次与颜色格式。 */
final class CodecCatalog {

    private CodecCatalog() {
    }

    static List<MediaCodecInfo> decodersFor(String mime) {
        List<MediaCodecInfo> found = new ArrayList<>();
        MediaCodecList list = new MediaCodecList(MediaCodecList.REGULAR_CODECS);
        for (MediaCodecInfo info : list.getCodecInfos()) {
            if (info.isEncoder()) {
                continue;
            }
            for (String type : info.getSupportedTypes()) {
                if (type.equalsIgnoreCase(mime)) {
                    found.add(info);
                    break;
                }
            }
        }
        return found;
    }

    static String defaultDecoder(String mime) {
        android.media.MediaCodec codec = null;
        try {
            codec = android.media.MediaCodec.createDecoderByType(mime);
            return codec.getName();
        } catch (Exception e) {
            return "无法创建 (" + e.getClass().getSimpleName() + ")";
        } finally {
            if (codec != null) {
                codec.release();
            }
        }
    }

    static String describe(MediaCodecInfo info, String mime) {
        StringBuilder text = new StringBuilder();
        text.append("  组件 ").append(info.getName())
                .append("  ").append(kind(info)).append('\n');
        MediaCodecInfo.CodecCapabilities caps;
        try {
            caps = info.getCapabilitiesForType(mime);
        } catch (IllegalArgumentException e) {
            return text.append("  该组件不声明 ").append(mime).toString();
        }
        MediaCodecInfo.VideoCapabilities video = caps.getVideoCapabilities();
        if (video != null) {
            text.append("  尺寸 宽 ").append(range(video.getSupportedWidths(), ""))
                    .append(" 高 ").append(range(video.getSupportedHeights(), ""))
                    .append(" 对齐 ").append(video.getWidthAlignment()).append('x')
                    .append(video.getHeightAlignment()).append('\n');
            text.append("  帧率 ").append(range(video.getSupportedFrameRates(), "fps"))
                    .append('\n');
            text.append("  码率 ").append(range(video.getBitrateRange(), "bps")).append('\n');
        }
        text.append("  颜色格式 ").append(colorFormats(caps.colorFormats)).append('\n');
        if (caps.profileLevels != null && caps.profileLevels.length > 0) {
            StringBuilder profiles = new StringBuilder();
            for (MediaCodecInfo.CodecProfileLevel level : caps.profileLevels) {
                if (profiles.length() > 0) {
                    profiles.append(' ');
                }
                profiles.append(profileName(mime, level.profile))
                        .append('/').append(levelName(mime, level.level));
            }
            text.append("  档次 ").append(profiles).append('\n');
        }
        return text.toString().trim();
    }

    static String kind(MediaCodecInfo info) {
        if (Build.VERSION.SDK_INT >= 29) {
            if (info.isHardwareAccelerated()) {
                return "[硬件]";
            }
            if (info.isSoftwareOnly()) {
                return "[软件]";
            }
            return "[未声明]";
        }
        String name = info.getName();
        boolean software = name.startsWith("OMX.google") || name.startsWith("c2.android");
        return software ? "[软件]" : "[硬件]";
    }

    static String colorFormatName(int format) {
        switch (format) {
            case MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface:
                return "Surface";
            case MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible:
                return "YUV420Flexible";
            case MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Planar:
                return "YUV420Planar";
            case MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420SemiPlanar:
                return "YUV420SemiPlanar";
            case MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420PackedPlanar:
                return "YUV420PackedPlanar";
            case MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420PackedSemiPlanar:
                return "YUV420PackedSemiPlanar";
            case MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV422Flexible:
                return "YUV422Flexible";
            case MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV444Flexible:
                return "YUV444Flexible";
            default:
                return String.format(Locale.US, "0x%08x", format);
        }
    }

    static String profileName(String mime, int profile) {
        if (mime.equalsIgnoreCase("video/avc")) {
            switch (profile) {
                case MediaCodecInfo.CodecProfileLevel.AVCProfileBaseline:
                    return "Baseline";
                case MediaCodecInfo.CodecProfileLevel.AVCProfileMain:
                    return "Main";
                case MediaCodecInfo.CodecProfileLevel.AVCProfileExtended:
                    return "Extended";
                case MediaCodecInfo.CodecProfileLevel.AVCProfileHigh:
                    return "High";
                case MediaCodecInfo.CodecProfileLevel.AVCProfileHigh10:
                    return "High10";
                case MediaCodecInfo.CodecProfileLevel.AVCProfileHigh422:
                    return "High422";
                case MediaCodecInfo.CodecProfileLevel.AVCProfileHigh444:
                    return "High444";
                default:
                    break;
            }
        } else if (mime.equalsIgnoreCase("video/hevc")) {
            switch (profile) {
                case MediaCodecInfo.CodecProfileLevel.HEVCProfileMain:
                    return "Main";
                case MediaCodecInfo.CodecProfileLevel.HEVCProfileMain10:
                    return "Main10";
                case MediaCodecInfo.CodecProfileLevel.HEVCProfileMainStill:
                    return "MainStill";
                default:
                    break;
            }
        } else if (mime.equalsIgnoreCase("video/x-vnd.on2.vp9")) {
            switch (profile) {
                case MediaCodecInfo.CodecProfileLevel.VP9Profile0:
                    return "Profile0";
                case MediaCodecInfo.CodecProfileLevel.VP9Profile1:
                    return "Profile1";
                case MediaCodecInfo.CodecProfileLevel.VP9Profile2:
                    return "Profile2";
                case MediaCodecInfo.CodecProfileLevel.VP9Profile3:
                    return "Profile3";
                default:
                    break;
            }
        }
        return String.valueOf(profile);
    }

    /** 等级号本身是位掩码，这里只给常见值附上读数，其余直接给数值。 */
    static String levelName(String mime, int level) {
        if (mime.equalsIgnoreCase("video/avc")) {
            switch (level) {
                case MediaCodecInfo.CodecProfileLevel.AVCLevel1:
                    return "1";
                case MediaCodecInfo.CodecProfileLevel.AVCLevel1b:
                    return "1b";
                case MediaCodecInfo.CodecProfileLevel.AVCLevel11:
                    return "1.1";
                case MediaCodecInfo.CodecProfileLevel.AVCLevel12:
                    return "1.2";
                case MediaCodecInfo.CodecProfileLevel.AVCLevel13:
                    return "1.3";
                case MediaCodecInfo.CodecProfileLevel.AVCLevel2:
                    return "2";
                case MediaCodecInfo.CodecProfileLevel.AVCLevel21:
                    return "2.1";
                case MediaCodecInfo.CodecProfileLevel.AVCLevel22:
                    return "2.2";
                case MediaCodecInfo.CodecProfileLevel.AVCLevel3:
                    return "3";
                case MediaCodecInfo.CodecProfileLevel.AVCLevel31:
                    return "3.1";
                case MediaCodecInfo.CodecProfileLevel.AVCLevel32:
                    return "3.2";
                case MediaCodecInfo.CodecProfileLevel.AVCLevel4:
                    return "4";
                case MediaCodecInfo.CodecProfileLevel.AVCLevel41:
                    return "4.1";
                case MediaCodecInfo.CodecProfileLevel.AVCLevel42:
                    return "4.2";
                case MediaCodecInfo.CodecProfileLevel.AVCLevel5:
                    return "5";
                case MediaCodecInfo.CodecProfileLevel.AVCLevel51:
                    return "5.1";
                case MediaCodecInfo.CodecProfileLevel.AVCLevel52:
                    return "5.2";
                default:
                    break;
            }
        } else if (mime.equalsIgnoreCase("video/hevc")) {
            switch (level) {
                case MediaCodecInfo.CodecProfileLevel.HEVCMainTierLevel1:
                    return "L1";
                case MediaCodecInfo.CodecProfileLevel.HEVCMainTierLevel2:
                    return "L2";
                case MediaCodecInfo.CodecProfileLevel.HEVCMainTierLevel21:
                    return "L2.1";
                case MediaCodecInfo.CodecProfileLevel.HEVCMainTierLevel3:
                    return "L3";
                case MediaCodecInfo.CodecProfileLevel.HEVCMainTierLevel31:
                    return "L3.1";
                case MediaCodecInfo.CodecProfileLevel.HEVCMainTierLevel4:
                    return "L4";
                case MediaCodecInfo.CodecProfileLevel.HEVCMainTierLevel41:
                    return "L4.1";
                case MediaCodecInfo.CodecProfileLevel.HEVCMainTierLevel5:
                    return "L5";
                case MediaCodecInfo.CodecProfileLevel.HEVCMainTierLevel51:
                    return "L5.1";
                case MediaCodecInfo.CodecProfileLevel.HEVCMainTierLevel52:
                    return "L5.2";
                case MediaCodecInfo.CodecProfileLevel.HEVCMainTierLevel6:
                    return "L6";
                case MediaCodecInfo.CodecProfileLevel.HEVCMainTierLevel61:
                    return "L6.1";
                case MediaCodecInfo.CodecProfileLevel.HEVCMainTierLevel62:
                    return "L6.2";
                default:
                    break;
            }
        }
        return String.valueOf(level);
    }

    private static String colorFormats(int[] formats) {
        if (formats == null || formats.length == 0) {
            return "无";
        }
        StringBuilder text = new StringBuilder();
        for (int format : formats) {
            if (text.length() > 0) {
                text.append(' ');
            }
            text.append(colorFormatName(format));
        }
        return text.toString();
    }

    private static String range(Range<?> range, String unit) {
        return range.getLower() + ".." + range.getUpper() + unit;
    }
}
