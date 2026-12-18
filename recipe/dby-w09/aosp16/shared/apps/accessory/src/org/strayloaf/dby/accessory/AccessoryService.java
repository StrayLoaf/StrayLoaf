// SPDX-License-Identifier: GPL-3.0-or-later
// 配件前台服务：监听蓝牙状态与绑定变化，为已绑定的笔和键盘维护辅助 GATT 连接。

package org.strayloaf.dby.accessory;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothManager;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.ServiceInfo;
import android.os.IBinder;
import android.util.Log;

import java.util.ArrayList;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;

public class AccessoryService extends Service implements GattConnection.Listener {
    static final String ACTION_RECONNECT = "org.strayloaf.dby.accessory.RECONNECT";
    static final String EXTRA_ADDRESS = "address";

    private static final String TAG = "StrayAccessoryService";
    private static final int NOTIFICATION_ID = 0x1001;
    private static final String CHANNEL_SERVICE = "accessory_service";
    private static final String CHANNEL_ALERTS = "accessory_alerts";

    private final Map<String, GattConnection> connections = new LinkedHashMap<>();
    private NotificationManager notificationManager;
    private boolean receiverRegistered;

    private final BroadcastReceiver bluetoothReceiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context context, Intent intent) {
            String action = intent.getAction();
            if (action == null) {
                return;
            }
            if (BluetoothAdapter.ACTION_STATE_CHANGED.equals(action)) {
                int state = intent.getIntExtra(BluetoothAdapter.EXTRA_STATE, BluetoothAdapter.ERROR);
                if (state == BluetoothAdapter.STATE_ON) {
                    refreshDevices();
                } else if (state == BluetoothAdapter.STATE_OFF
                        || state == BluetoothAdapter.STATE_TURNING_OFF) {
                    closeAllConnections();
                    publishStatuses();
                }
                return;
            }
            BluetoothDevice device = intent.getParcelableExtra(
                    BluetoothDevice.EXTRA_DEVICE, BluetoothDevice.class);
            if (BluetoothDevice.ACTION_BOND_STATE_CHANGED.equals(action)) {
                refreshDevices();
            } else if (BluetoothDevice.ACTION_ACL_CONNECTED.equals(action) && device != null) {
                GattConnection connection = connections.get(device.getAddress());
                if (connection != null) {
                    connection.onAclConnected();
                } else {
                    refreshDevices();
                }
            }
        }
    };

    static void start(Context context) {
        context.startForegroundService(new Intent(context, AccessoryService.class));
    }

    static void requestReconnect(Context context, String address) {
        Intent intent = new Intent(context, AccessoryService.class);
        intent.setAction(ACTION_RECONNECT);
        intent.putExtra(EXTRA_ADDRESS, address);
        context.startForegroundService(intent);
    }

    @Override
    public void onCreate() {
        super.onCreate();
        notificationManager = getSystemService(NotificationManager.class);
        createChannels();
        startInForeground();
        IntentFilter filter = new IntentFilter();
        filter.addAction(BluetoothAdapter.ACTION_STATE_CHANGED);
        filter.addAction(BluetoothDevice.ACTION_BOND_STATE_CHANGED);
        filter.addAction(BluetoothDevice.ACTION_ACL_CONNECTED);
        // 蓝牙广播由 com.android.bluetooth 进程发出，过滤动作受蓝牙权限保护，
        // 动态接收方须使用 EXPORTED 才能收到系统蓝牙进程发出的广播。
        registerReceiver(bluetoothReceiver, filter, Context.RECEIVER_EXPORTED);
        receiverRegistered = true;
        refreshDevices();
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        startInForeground();
        if (intent != null && ACTION_RECONNECT.equals(intent.getAction())) {
            String address = intent.getStringExtra(EXTRA_ADDRESS);
            GattConnection connection = address == null ? null : connections.get(address);
            if (connection != null) {
                connection.requestDirectConnect();
            } else {
                refreshDevices();
            }
        } else {
            refreshDevices();
        }
        return START_STICKY;
    }

    @Override
    public void onDestroy() {
        if (receiverRegistered) {
            unregisterReceiver(bluetoothReceiver);
            receiverRegistered = false;
        }
        closeAllConnections();
        AccessoryStatusStore.clear();
        stopForeground(STOP_FOREGROUND_REMOVE);
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    @Override
    public void onConnectionUpdated(GattConnection connection) {
        publishStatuses();
    }

    private void createChannels() {
        NotificationChannel serviceChannel = new NotificationChannel(
                CHANNEL_SERVICE, "配件连接", NotificationManager.IMPORTANCE_LOW);
        serviceChannel.setDescription("保持已配对配件的辅助连接并显示电量");
        serviceChannel.setShowBadge(false);
        notificationManager.createNotificationChannel(serviceChannel);

        NotificationChannel alertChannel = new NotificationChannel(
                CHANNEL_ALERTS, "配件接入", NotificationManager.IMPORTANCE_HIGH);
        alertChannel.setDescription("配件接入与首次连接引导提醒");
        notificationManager.createNotificationChannel(alertChannel);
    }

    private void startInForeground() {
        Notification notification = buildServiceNotification();
        startForeground(
                NOTIFICATION_ID,
                notification,
                ServiceInfo.FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE);
    }

    private BluetoothAdapter bluetoothAdapter() {
        BluetoothManager manager = getSystemService(BluetoothManager.class);
        return manager == null ? null : manager.getAdapter();
    }

    private void refreshDevices() {
        BluetoothAdapter adapter = bluetoothAdapter();
        if (adapter == null || !adapter.isEnabled()) {
            closeAllConnections();
            publishStatuses();
            return;
        }
        Set<BluetoothDevice> bonded;
        try {
            bonded = adapter.getBondedDevices();
        } catch (SecurityException e) {
            Log.w(TAG, "缺少 BLUETOOTH_CONNECT，无法枚举已绑定设备", e);
            closeAllConnections();
            publishStatuses();
            return;
        }
        Map<String, BluetoothDevice> active = new LinkedHashMap<>();
        for (BluetoothDevice device : bonded) {
            String name;
            try {
                name = device.getName();
            } catch (SecurityException e) {
                continue;
            }
            if (AccessoryCatalog.classifyName(name) != null) {
                active.put(device.getAddress(), device);
            }
        }

        Iterator<Map.Entry<String, GattConnection>> iterator = connections.entrySet().iterator();
        while (iterator.hasNext()) {
            Map.Entry<String, GattConnection> entry = iterator.next();
            if (!active.containsKey(entry.getKey())) {
                entry.getValue().close();
                iterator.remove();
            }
        }

        List<GattConnection> added = new ArrayList<>();
        for (Map.Entry<String, BluetoothDevice> entry : active.entrySet()) {
            if (connections.containsKey(entry.getKey())) {
                continue;
            }
            BluetoothDevice device = entry.getValue();
            AccessoryCatalog.Kind kind = AccessoryCatalog.classifyName(device.getName());
            if (kind == null) {
                continue;
            }
            GattConnection connection = new GattConnection(this, device, kind, this);
            connections.put(entry.getKey(), connection);
            added.add(connection);
        }
        publishStatuses();
        for (GattConnection connection : added) {
            connection.requestDirectConnect();
        }
    }

    private void closeAllConnections() {
        for (GattConnection connection : connections.values()) {
            connection.close();
        }
        connections.clear();
    }

    private void publishStatuses() {
        Map<String, AccessoryStatus> statuses = new LinkedHashMap<>();
        for (GattConnection connection : connections.values()) {
            statuses.put(
                    connection.address(),
                    new AccessoryStatus(
                            connection.address(),
                            connection.displayName(),
                            connection.kind(),
                            connection.isConnected(),
                            connection.batteryPercent(),
                            connection.stateText(),
                            connection.isKeepaliveSubscribed(),
                            connection.inventory()));
        }
        AccessoryStatusStore.replaceAll(statuses);
        notificationManager.notify(NOTIFICATION_ID, buildServiceNotification());
    }

    private Notification buildServiceNotification() {
        String summary;
        if (connections.isEmpty()) {
            summary = "没有已绑定的配件";
        } else {
            StringBuilder out = new StringBuilder();
            for (GattConnection connection : connections.values()) {
                if (out.length() > 0) {
                    out.append("　").append('|').append("　");
                }
                out.append(connection.kind().label).append(' ');
                if (connection.isConnected()) {
                    if (connection.batteryPercent() >= 0) {
                        out.append(connection.batteryPercent()).append('%');
                    } else {
                        out.append("已连接");
                    }
                } else {
                    out.append(connection.stateText());
                }
            }
            summary = out.toString();
        }
        Intent open = new Intent(this, MainActivity.class);
        PendingIntent contentIntent = PendingIntent.getActivity(
                this,
                0,
                open,
                PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
        return new Notification.Builder(this, CHANNEL_SERVICE)
                .setSmallIcon(R.drawable.ic_stat_accessory)
                .setContentTitle("配件服务")
                .setContentText(summary)
                .setOngoing(true)
                .setOnlyAlertOnce(true)
                .setCategory(Notification.CATEGORY_SERVICE)
                .setContentIntent(contentIntent)
                .build();
    }
}
