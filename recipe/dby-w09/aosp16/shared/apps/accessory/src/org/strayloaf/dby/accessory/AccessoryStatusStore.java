// SPDX-License-Identifier: GPL-3.0-or-later
// 进程内共享的配件状态表：服务写入，界面订阅刷新。

package org.strayloaf.dby.accessory;

import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.CopyOnWriteArrayList;

final class AccessoryStatusStore {
    interface Listener {
        void onStatusesChanged();
    }

    private static final Map<String, AccessoryStatus> STATUSES = new LinkedHashMap<>();
    private static final CopyOnWriteArrayList<Listener> LISTENERS = new CopyOnWriteArrayList<>();

    private AccessoryStatusStore() {}

    static synchronized void replaceAll(Map<String, AccessoryStatus> statuses) {
        STATUSES.clear();
        STATUSES.putAll(statuses);
        notifyListeners();
    }

    static synchronized void clear() {
        if (STATUSES.isEmpty()) {
            return;
        }
        STATUSES.clear();
        notifyListeners();
    }

    static synchronized AccessoryStatus get(String address) {
        return STATUSES.get(address);
    }

    static synchronized List<AccessoryStatus> snapshot() {
        return new ArrayList<>(STATUSES.values());
    }

    static void addListener(Listener listener) {
        LISTENERS.addIfAbsent(listener);
    }

    static void removeListener(Listener listener) {
        LISTENERS.remove(listener);
    }

    private static void notifyListeners() {
        for (Listener listener : LISTENERS) {
            listener.onStatusesChanged();
        }
    }
}
