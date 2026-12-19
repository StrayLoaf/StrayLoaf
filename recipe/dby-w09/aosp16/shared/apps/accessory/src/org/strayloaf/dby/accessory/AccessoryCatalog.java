// SPDX-License-Identifier: GPL-3.0-or-later
// 配件识别与蓝牙 UUID 常量：名称归类、广播摘要与标准 16 位 UUID 匹配。

package org.strayloaf.dby.accessory;

import android.bluetooth.le.ScanRecord;
import android.os.ParcelUuid;
import android.util.SparseArray;

import java.util.Locale;
import java.util.Map;
import java.util.UUID;

final class AccessoryCatalog {
    // 标准 Bluetooth Base UUID 的低位固定部分，16 位短号位于高位字的最高 16 位。
    private static final long BASE_UUID_LSB = 0x800000805f9b34fbL;

    static final UUID BATTERY_SERVICE = shortUuid(0x180f);
    static final UUID BATTERY_LEVEL = shortUuid(0x2a19);
    static final UUID CCCD = shortUuid(0x2902);
    static final int VENDOR_KEEPALIVE_SHORT = 0xfe42;
    // 笔的厂商 GATT 树使用私有基 UUID：服务 fe40、写特征 fe41、通知特征 fe42。
    static final UUID VENDOR_SERVICE =
            UUID.fromString("0000fe40-cc7a-482a-984a-7f2ed5b3e512");
    static final UUID VENDOR_WRITE =
            UUID.fromString("0000fe41-cc7a-482a-984a-7f2ed5b3e512");
    static final UUID VENDOR_KEEPALIVE =
            UUID.fromString("0000fe42-cc7a-482a-984a-7f2ed5b3e512");

    // 笔连接后向 fe41 写入的三帧 HPP 能力协商序列，字节内容来自笔连接抓包。
    static final byte[][] PEN_HANDSHAKE = {
        {0x2d, 0x06, 0x01, 0x01, 0x01},
        {0x53, 0x0f, (byte) 0xfe, 0x01, (byte) 0xfe, 0x01, (byte) 0xf1,
                0x04, (byte) 0xeb, 0x05, 0x58, 0x02, 0x1a, 0x41, 0x0a, 0x01, 0x02},
        {0x2d, 0x01, 0x01, 0x01, 0x02},
    };
    static final int HUAWEI_COMPANY_ID = 0x053a;

    enum Kind {
        PEN("触控笔", "HUAWEI M-Pencil 3",
                "将触控笔吸附在平板侧边并保持吸附，再开始扫描。配对时请在系统对话框中确认。"),
        KEYBOARD("键盘", "HUAWEI MatePad Keyboard",
                "将键盘吸附在平板背面并保持吸附，再开始扫描。配对时请在系统对话框中确认。");

        final String label;
        final String defaultName;
        final String guidance;

        Kind(String label, String defaultName, String guidance) {
            this.label = label;
            this.defaultName = defaultName;
            this.guidance = guidance;
        }
    }

    private AccessoryCatalog() {}

    static UUID shortUuid(int value) {
        long msb = ((long) value) << 32 | 0x00001000L;
        return new UUID(msb, BASE_UUID_LSB);
    }

    static boolean matchesShort(UUID uuid, int value) {
        return uuid != null
                && uuid.getMostSignificantBits() >>> 32 == value
                && uuid.getLeastSignificantBits() == BASE_UUID_LSB;
    }

    static boolean isKeepaliveUuid(UUID uuid) {
        return VENDOR_KEEPALIVE.equals(uuid) || matchesShort(uuid, VENDOR_KEEPALIVE_SHORT);
    }

    static boolean isVendorWriteUuid(UUID uuid) {
        return VENDOR_WRITE.equals(uuid);
    }

    static Kind classifyName(String name) {
        if (name == null || name.isEmpty()) {
            return null;
        }
        String lower = name.toLowerCase(Locale.ROOT);
        if (lower.contains("m-pencil") || lower.contains("m-pen") || lower.contains("huawei pencil")) {
            return Kind.PEN;
        }
        if (lower.contains("matepad keyboard") || lower.contains("huawei keyboard")
                || lower.contains("keyboard")) {
            return Kind.KEYBOARD;
        }
        return null;
    }

    static String describe(ScanRecord record) {
        if (record == null) {
            return "null";
        }
        StringBuilder out = new StringBuilder();
        out.append("flags=0x").append(Integer.toHexString(record.getAdvertiseFlags()));
        out.append(" tx=").append(record.getTxPowerLevel());
        if (record.getServiceUuids() != null) {
            out.append(" uuids=").append(record.getServiceUuids());
        }
        SparseArray<byte[]> manufacturer = record.getManufacturerSpecificData();
        if (manufacturer != null) {
            for (int i = 0; i < manufacturer.size(); i++) {
                out.append(" mfr=0x").append(Integer.toHexString(manufacturer.keyAt(i)))
                        .append(':').append(hex(manufacturer.valueAt(i)));
            }
        }
        Map<ParcelUuid, byte[]> serviceData = record.getServiceData();
        if (serviceData != null) {
            for (Map.Entry<ParcelUuid, byte[]> entry : serviceData.entrySet()) {
                out.append(" data=").append(entry.getKey()).append(':').append(hex(entry.getValue()));
            }
        }
        return out.toString();
    }

    static String hex(byte[] bytes) {
        if (bytes == null) {
            return "";
        }
        StringBuilder out = new StringBuilder(bytes.length * 2);
        for (byte b : bytes) {
            out.append(String.format(Locale.ROOT, "%02x", b & 0xff));
        }
        return out.toString();
    }
}
