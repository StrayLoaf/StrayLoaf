// SPDX-License-Identifier: GPL-3.0-or-later
// 单个配件的界面快照：连接状态、电量与 GATT 枚举结果。

package org.strayloaf.dby.accessory;

final class AccessoryStatus {
    final String address;
    final String name;
    final AccessoryCatalog.Kind kind;
    final boolean connected;
    final int batteryPercent;
    final String stateText;
    final boolean keepaliveSubscribed;
    final String inventory;

    AccessoryStatus(
            String address,
            String name,
            AccessoryCatalog.Kind kind,
            boolean connected,
            int batteryPercent,
            String stateText,
            boolean keepaliveSubscribed,
            String inventory) {
        this.address = address;
        this.name = name;
        this.kind = kind;
        this.connected = connected;
        this.batteryPercent = batteryPercent;
        this.stateText = stateText;
        this.keepaliveSubscribed = keepaliveSubscribed;
        this.inventory = inventory;
    }

    String batteryText() {
        return batteryPercent >= 0 ? batteryPercent + "%" : "电量未知";
    }

    String summaryText() {
        StringBuilder out = new StringBuilder();
        out.append(stateText);
        if (batteryPercent >= 0) {
            out.append(" · 电量 ").append(batteryPercent).append('%');
        }
        if (keepaliveSubscribed) {
            out.append(" · fe42 已订阅");
        }
        return out.toString();
    }
}
