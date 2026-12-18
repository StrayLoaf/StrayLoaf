// SPDX-License-Identifier: GPL-3.0-or-later
// 开机与升级后拉起配件服务：只有已存在已知配件绑定时才启动前台服务。

package org.strayloaf.dby.accessory;

import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothManager;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.util.Log;

public class BootReceiver extends BroadcastReceiver {
    private static final String TAG = "StrayAccessoryBoot";

    @Override
    public void onReceive(Context context, Intent intent) {
        if (!hasBondedAccessory(context)) {
            return;
        }
        try {
            AccessoryService.start(context);
        } catch (RuntimeException e) {
            Log.w(TAG, "无法在开机广播中启动配件服务", e);
        }
    }

    private boolean hasBondedAccessory(Context context) {
        BluetoothManager manager = context.getSystemService(BluetoothManager.class);
        BluetoothAdapter adapter = manager == null ? null : manager.getAdapter();
        if (adapter == null) {
            return false;
        }
        try {
            for (BluetoothDevice device : adapter.getBondedDevices()) {
                if (AccessoryCatalog.classifyName(device.getName()) != null) {
                    return true;
                }
            }
        } catch (SecurityException e) {
            Log.w(TAG, "缺少 BLUETOOTH_CONNECT，跳过开机启动", e);
        }
        return false;
    }
}
