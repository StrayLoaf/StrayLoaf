// SPDX-License-Identifier: GPL-3.0-or-later

package org.strayloaf.accessory;

import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothGatt;
import android.bluetooth.BluetoothGattCallback;
import android.bluetooth.BluetoothGattCharacteristic;
import android.bluetooth.BluetoothGattDescriptor;
import android.bluetooth.BluetoothGattService;
import android.bluetooth.BluetoothProfile;
import android.bluetooth.BluetoothStatusCodes;
import android.content.Context;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;

import java.nio.charset.StandardCharsets;
import java.util.ArrayDeque;
import java.util.List;
import java.util.Queue;
import java.util.UUID;

final class GattConnection {
    interface Listener {
        void onConnectionUpdated(GattConnection connection);
    }

    private interface GattOp {
        boolean start(BluetoothGatt gatt);
    }

    private static final String TAG = "StrayAccessoryGatt";
    private static final int[] RETRY_DELAYS_MS = {5000, 10000, 20000, 30000};
    private static final long WATCHDOG_INTERVAL_MS = 5000;

    private final Context context;
    private final BluetoothDevice device;
    private final AccessoryCatalog.Kind kind;
    private final Listener listener;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private final Queue<GattOp> operations = new ArrayDeque<>();

    private BluetoothGatt gatt;
    private boolean closed;
    private boolean connecting;
    private boolean connected;
    private boolean servicesDiscovered;
    private boolean opInFlight;
    private boolean reconnectPending;
    private int retryIndex;
    private int batteryPercent = -1;
    private boolean batterySubscribing;
    private boolean batterySubscribed;
    private boolean keepaliveSubscribing;
    private boolean keepaliveSubscribed;
    private boolean handshakeStarted;
    private BluetoothGattCharacteristic batteryCharacteristic;
    private BluetoothGattCharacteristic keepaliveCharacteristic;
    private BluetoothGattCharacteristic handshakeCharacteristic;
    private String stateText = "等待连接";
    private String inventory = "";

    private final Runnable reconnectTask = () -> {
        reconnectPending = false;
        connect(true);
    };

    private final Runnable watchdogTask = new Runnable() {
        @Override
        public void run() {
            if (closed) {
                return;
            }
            scheduleSubscriptions();
            handler.postDelayed(this, WATCHDOG_INTERVAL_MS);
        }
    };

    private final BluetoothGattCallback callback = new BluetoothGattCallback() {
        @Override
        public void onConnectionStateChange(BluetoothGatt g, int status, int newState) {
            handler.post(() -> handleConnectionState(g, status, newState));
        }

        @Override
        public void onServicesDiscovered(BluetoothGatt g, int status) {
            handler.post(() -> handleServicesDiscovered(g, status));
        }

        @Override
        public void onDescriptorWrite(BluetoothGatt g, BluetoothGattDescriptor descriptor, int status) {
            handler.post(() -> handleDescriptorWrite(g, descriptor, status));
        }

        @Override
        public void onCharacteristicRead(
                BluetoothGatt g,
                BluetoothGattCharacteristic characteristic,
                byte[] value,
                int status) {
            byte[] copy = value == null ? null : value.clone();
            handler.post(() -> handleCharacteristicRead(g, characteristic, copy, status));
        }

        @Override
        public void onCharacteristicChanged(
                BluetoothGatt g,
                BluetoothGattCharacteristic characteristic,
                byte[] value) {
            byte[] copy = value == null ? null : value.clone();
            handler.post(() -> handleCharacteristicChanged(g, characteristic, copy));
        }
    };

    GattConnection(
            Context context,
            BluetoothDevice device,
            AccessoryCatalog.Kind kind,
            Listener listener) {
        this.context = context.getApplicationContext();
        this.device = device;
        this.kind = kind;
        this.listener = listener;
        handler.postDelayed(watchdogTask, WATCHDOG_INTERVAL_MS);
    }

    String address() {
        return device.getAddress();
    }

    AccessoryCatalog.Kind kind() {
        return kind;
    }

    String displayName() {
        try {
            String name = device.getName();
            if (name != null && !name.isEmpty()) {
                return name;
            }
        } catch (SecurityException e) {
            Log.w(TAG, "读取设备名称缺少 BLUETOOTH_CONNECT", e);
        }
        return kind.defaultName;
    }

    int batteryPercent() {
        return batteryPercent;
    }

    boolean isConnected() {
        return connected;
    }

    boolean isKeepaliveSubscribed() {
        return keepaliveSubscribed;
    }

    String stateText() {
        return stateText;
    }

    String inventory() {
        return inventory;
    }

    void connectInitial() {
        connect(true);
    }

    void onAclConnected() {
        handler.post(() -> {
            if (closed || connected) {
                return;
            }
            cancelReconnect();
            closeCurrentGatt();
            connect(false);
        });
    }

    void requestDirectConnect() {
        handler.post(() -> {
            if (closed) {
                return;
            }
            cancelReconnect();
            closeCurrentGatt();
            connect(false);
        });
    }

    void close() {
        closed = true;
        handler.removeCallbacks(reconnectTask);
        handler.removeCallbacks(watchdogTask);
        reconnectPending = false;
        closeCurrentGatt();
        operations.clear();
        opInFlight = false;
    }

    private void connect(boolean autoConnect) {
        if (closed || connecting || connected) {
            return;
        }
        closeCurrentGatt();
        connecting = true;
        stateText = autoConnect ? "等待配件" : "连接中";
        notifyListener();
        BluetoothGatt newGatt;
        try {
            newGatt = device.connectGatt(
                    context, autoConnect, callback, BluetoothDevice.TRANSPORT_LE);
        } catch (SecurityException e) {
            Log.w(TAG, displayName() + " 缺少 BLUETOOTH_CONNECT", e);
            connecting = false;
            stateText = "缺少蓝牙权限";
            notifyListener();
            return;
        }
        if (newGatt == null) {
            connecting = false;
            stateText = "连接启动失败";
            notifyListener();
            scheduleReconnect();
            return;
        }
        gatt = newGatt;
        Log.i(TAG, displayName() + " connectGatt autoConnect=" + autoConnect);
    }

    private void closeCurrentGatt() {
        BluetoothGatt old = gatt;
        gatt = null;
        connecting = false;
        connected = false;
        servicesDiscovered = false;
        opInFlight = false;
        operations.clear();
        clearCharacteristics();
        if (old != null) {
            try {
                old.disconnect();
            } catch (SecurityException e) {
                Log.w(TAG, "断开 GATT 缺少 BLUETOOTH_CONNECT", e);
            }
            old.close();
        }
    }

    private void clearCharacteristics() {
        batteryCharacteristic = null;
        keepaliveCharacteristic = null;
        handshakeCharacteristic = null;
        batterySubscribing = false;
        batterySubscribed = false;
        keepaliveSubscribing = false;
        keepaliveSubscribed = false;
        handshakeStarted = false;
    }

    private void scheduleReconnect() {
        if (closed || reconnectPending) {
            return;
        }
        int delay = RETRY_DELAYS_MS[Math.min(retryIndex, RETRY_DELAYS_MS.length - 1)];
        retryIndex++;
        reconnectPending = true;
        stateText = "等待重连";
        notifyListener();
        handler.postDelayed(reconnectTask, delay);
    }

    private void cancelReconnect() {
        handler.removeCallbacks(reconnectTask);
        reconnectPending = false;
    }

    private void handleConnectionState(BluetoothGatt g, int status, int newState) {
        if (g != gatt) {
            return;
        }
        if (newState == BluetoothProfile.STATE_CONNECTED) {
            connecting = false;
            connected = true;
            retryIndex = 0;
            stateText = "已连接";
            Log.i(TAG, displayName() + " GATT connected");
            publishBluetoothMetadata();
            notifyListener();
            boolean started = g.discoverServices();
            if (!started) {
                failConnection("服务发现未能启动");
            }
            return;
        }
        if (newState == BluetoothProfile.STATE_DISCONNECTED) {
            gatt = null;
            connecting = false;
            connected = false;
            servicesDiscovered = false;
            opInFlight = false;
            operations.clear();
            clearCharacteristics();
            g.close();
            stateText = status == BluetoothGatt.GATT_SUCCESS ? "已断开" : "连接中断(" + status + ")";
            Log.i(TAG, displayName() + " GATT disconnected status=" + status);
            notifyListener();
            scheduleReconnect();
        }
    }

    private void handleServicesDiscovered(BluetoothGatt g, int status) {
        if (g != gatt) {
            return;
        }
        if (status != BluetoothGatt.GATT_SUCCESS) {
            failConnection("服务发现失败(" + status + ")");
            return;
        }
        servicesDiscovered = true;
        StringBuilder dump = new StringBuilder();
        List<BluetoothGattService> services = g.getServices();
        for (BluetoothGattService service : services) {
            dump.append("service ").append(service.getUuid()).append('\n');
            for (BluetoothGattCharacteristic characteristic : service.getCharacteristics()) {
                dump.append("  char ").append(characteristic.getUuid())
                        .append(" props=0x")
                        .append(Integer.toHexString(characteristic.getProperties()))
                        .append('\n');
                if (AccessoryCatalog.matchesShort(characteristic.getUuid(), 0x2a19)) {
                    batteryCharacteristic = characteristic;
                }
                if (AccessoryCatalog.isKeepaliveUuid(characteristic.getUuid())) {
                    keepaliveCharacteristic = characteristic;
                }
                if (AccessoryCatalog.isVendorWriteUuid(characteristic.getUuid())) {
                    handshakeCharacteristic = characteristic;
                }
            }
        }
        inventory = dump.toString();
        Log.i(TAG, displayName() + " GATT 枚举:\n" + inventory);
        stateText = "已连接";
        notifyListener();
        scheduleSubscriptions();
    }

    private void scheduleSubscriptions() {
        if (closed || !connected || !servicesDiscovered || gatt == null) {
            return;
        }
        if (batteryCharacteristic != null && !batterySubscribed && !batterySubscribing) {
            batterySubscribing = true;
            enqueueSubscriptions(batteryCharacteristic, true);
        }
        if (keepaliveCharacteristic != null
                && !keepaliveSubscribed
                && !keepaliveSubscribing) {
            keepaliveSubscribing = true;
            enqueueSubscriptions(keepaliveCharacteristic, false);
        }
    }

    private void enqueueSubscriptions(BluetoothGattCharacteristic characteristic, boolean battery) {
        BluetoothGattDescriptor cccd = characteristic.getDescriptor(AccessoryCatalog.CCCD);
        if (cccd == null) {
            Log.w(TAG, displayName() + " 特征缺少 CCCD: " + characteristic.getUuid());
            if (battery) {
                batterySubscribing = false;
            } else {
                keepaliveSubscribing = false;
            }
            return;
        }
        boolean local;
        try {
            local = gatt.setCharacteristicNotification(characteristic, true);
        } catch (SecurityException e) {
            local = false;
        }
        if (!local) {
            Log.w(TAG, displayName() + " 本地通知启用失败: " + characteristic.getUuid());
            if (battery) {
                batterySubscribing = false;
            } else {
                keepaliveSubscribing = false;
            }
            return;
        }
        enqueue(g -> g.writeDescriptor(
                        cccd, BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE)
                == BluetoothStatusCodes.SUCCESS);
        if (battery) {
            enqueue(g -> g.readCharacteristic(characteristic));
        }
    }

    private void enqueue(GattOp operation) {
        if (closed) {
            return;
        }
        operations.add(operation);
        drainOperations();
    }

    private void drainOperations() {
        if (closed || opInFlight || gatt == null || !connected) {
            return;
        }
        GattOp operation = operations.poll();
        if (operation == null) {
            return;
        }
        opInFlight = true;
        boolean started;
        try {
            started = operation.start(gatt);
        } catch (SecurityException e) {
            Log.w(TAG, displayName() + " GATT 操作缺少权限", e);
            started = false;
        }
        if (!started) {
            opInFlight = false;
            failConnection("GATT 操作启动失败");
        }
    }

    private void handleDescriptorWrite(
            BluetoothGatt g, BluetoothGattDescriptor descriptor, int status) {
        if (g != gatt) {
            return;
        }
        UUID uuid = descriptor.getCharacteristic().getUuid();
        boolean success = status == BluetoothGatt.GATT_SUCCESS;
        if (AccessoryCatalog.matchesShort(uuid, 0x2a19)) {
            batterySubscribing = false;
            batterySubscribed = success;
        }
        if (AccessoryCatalog.isKeepaliveUuid(uuid)) {
            keepaliveSubscribing = false;
            keepaliveSubscribed = success;
        }
        if (!success) {
            Log.w(TAG, displayName() + " CCCD 写入失败 status=" + status + " uuid=" + uuid);
        } else {
            Log.i(TAG, displayName() + " 通知已订阅: " + uuid);
        }
        if (success && kind == AccessoryCatalog.Kind.PEN
                && AccessoryCatalog.isKeepaliveUuid(uuid)) {
            schedulePenHandshake();
        }
        notifyListener();
        completeOperation();
    }

    private void schedulePenHandshake() {
        if (closed || handshakeStarted || handshakeCharacteristic == null
                || kind != AccessoryCatalog.Kind.PEN) {
            return;
        }
        handshakeStarted = true;
        for (byte[] frame : AccessoryCatalog.PEN_HANDSHAKE) {
            byte[] payload = frame.clone();
            enqueue(g -> {
                int status;
                try {
                    status = g.writeCharacteristic(
                            handshakeCharacteristic,
                            payload,
                            BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE);
                } catch (SecurityException e) {
                    Log.w(TAG, displayName() + " HPP 握手写缺少权限", e);
                    return false;
                }
                if (status != BluetoothStatusCodes.SUCCESS) {
                    Log.w(TAG, displayName() + " HPP 握手写启动失败 status=" + status);
                    return false;
                }
                handler.postDelayed(this::completeOperation, 40);
                return true;
            });
        }
        Log.i(TAG, displayName() + " 启动 HPP 握手写入 "
                + AccessoryCatalog.PEN_HANDSHAKE.length + " 帧");
    }

    private void handleCharacteristicRead(
            BluetoothGatt g,
            BluetoothGattCharacteristic characteristic,
            byte[] value,
            int status) {
        if (g != gatt) {
            return;
        }
        if (status == BluetoothGatt.GATT_SUCCESS
                && AccessoryCatalog.matchesShort(characteristic.getUuid(), 0x2a19)) {
            updateBattery(value);
        } else if (status != BluetoothGatt.GATT_SUCCESS) {
            Log.w(TAG, displayName() + " 读取特征失败 status=" + status
                    + " uuid=" + characteristic.getUuid());
        }
        completeOperation();
    }

    private void handleCharacteristicChanged(
            BluetoothGatt g,
            BluetoothGattCharacteristic characteristic,
            byte[] value) {
        if (g != gatt) {
            return;
        }
        if (AccessoryCatalog.matchesShort(characteristic.getUuid(), 0x2a19)) {
            updateBattery(value);
            return;
        }
        if (AccessoryCatalog.isKeepaliveUuid(characteristic.getUuid())) {
            Log.i(TAG, displayName() + " fe42 通知: " + AccessoryCatalog.hex(value));
            int percent = decodeVendorBattery(value);
            if (percent >= 0) {
                updateBattery(percent);
            }
        }
    }

    private int decodeVendorBattery(byte[] value) {
        return -1;
    }

    private void updateBattery(byte[] value) {
        if (value == null || value.length < 1) {
            return;
        }
        updateBattery(value[0] & 0xff);
    }

    private void updateBattery(int percent) {
        if (percent < 0 || percent > 100 || percent == batteryPercent) {
            return;
        }
        batteryPercent = percent;
        Log.i(TAG, displayName() + " 电量 " + percent + "%");
        publishBluetoothMetadata();
        notifyListener();
    }

    private void publishBluetoothMetadata() {
        if (kind != AccessoryCatalog.Kind.PEN) {
            return;
        }
        try {
            device.setMetadata(
                    BluetoothDevice.METADATA_DEVICE_TYPE,
                    BluetoothDevice.DEVICE_TYPE_STYLUS.getBytes(StandardCharsets.UTF_8));
            if (batteryPercent >= 0) {
                device.setMetadata(
                        BluetoothDevice.METADATA_MAIN_BATTERY,
                        Integer.toString(batteryPercent).getBytes(StandardCharsets.UTF_8));
            }
        } catch (SecurityException e) {
            Log.w(TAG, "写入手写笔蓝牙元数据缺少 BLUETOOTH_PRIVILEGED", e);
        }
    }

    private void completeOperation() {
        opInFlight = false;
        drainOperations();
    }

    private void failConnection(String reason) {
        Log.w(TAG, displayName() + ": " + reason);
        BluetoothGatt old = gatt;
        gatt = null;
        connecting = false;
        connected = false;
        servicesDiscovered = false;
        opInFlight = false;
        operations.clear();
        clearCharacteristics();
        if (old != null) {
            try {
                old.disconnect();
            } catch (SecurityException e) {
                Log.w(TAG, "断开 GATT 缺少 BLUETOOTH_CONNECT", e);
            }
            old.close();
        }
        stateText = reason;
        notifyListener();
        scheduleReconnect();
    }

    private void notifyListener() {
        if (!closed) {
            listener.onConnectionUpdated(this);
        }
    }
}
