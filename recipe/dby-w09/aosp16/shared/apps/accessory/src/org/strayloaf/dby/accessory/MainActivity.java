// SPDX-License-Identifier: GPL-3.0-or-later
// 配件主界面：已有配件的连接与电量状态，BLE 扫描发现，调用系统配对流程。

package org.strayloaf.dby.accessory;

import android.Manifest;
import android.app.Activity;
import android.app.AlertDialog;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothManager;
import android.bluetooth.le.BluetoothLeScanner;
import android.bluetooth.le.ScanCallback;
import android.bluetooth.le.ScanResult;
import android.bluetooth.le.ScanSettings;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.graphics.Color;
import android.graphics.Insets;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.View;
import android.view.WindowInsets;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.util.ArrayList;
import java.util.Comparator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

public class MainActivity extends Activity {
    private static final String TAG = "StrayAccessoryMain";
    private static final int REQUEST_PERMISSIONS = 1;
    private static final long SCAN_TIMEOUT_MS = 30000;

    private static final String[] REQUIRED_PERMISSIONS = {
            Manifest.permission.BLUETOOTH_SCAN,
            Manifest.permission.BLUETOOTH_CONNECT,
            Manifest.permission.ACCESS_FINE_LOCATION,
            Manifest.permission.POST_NOTIFICATIONS,
    };

    private static final class ScannedDevice {
        final BluetoothDevice device;
        final String name;
        final AccessoryCatalog.Kind kind;
        int rssi;
        long lastSeen;

        ScannedDevice(
                BluetoothDevice device,
                String name,
                AccessoryCatalog.Kind kind,
                int rssi,
                long lastSeen) {
            this.device = device;
            this.name = name;
            this.kind = kind;
            this.rssi = rssi;
            this.lastSeen = lastSeen;
        }
    }

    private final Handler handler = new Handler(Looper.getMainLooper());
    private final Map<String, ScannedDevice> scanResults = new LinkedHashMap<>();
    private final List<String> loggedScanDevices = new ArrayList<>();

    private BluetoothAdapter adapter;
    private BluetoothLeScanner scanner;
    private boolean scanning;
    private boolean nearbyRefreshPending;
    private boolean receiverRegistered;

    private LinearLayout bondedContainer;
    private LinearLayout nearbyContainer;
    private TextView scanStatusView;
    private Button scanButton;
    private String scanMessage = "点击开始扫描附近的配件";

    private final Runnable scanTimeoutTask = () -> stopScan("扫描已超时，请重新吸附配件后再扫描");

    private final Runnable nearbyRefreshTask = () -> {
        nearbyRefreshPending = false;
        rebuildNearby();
    };

    private final AccessoryStatusStore.Listener statusListener = () -> {
        rebuildBonded();
        rebuildNearby();
    };

    private final BroadcastReceiver bluetoothReceiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context context, Intent intent) {
            rebuildBonded();
            rebuildNearby();
            updateScanUi();
        }
    };

    private final ScanCallback scanCallback = new ScanCallback() {
        @Override
        public void onScanResult(int callbackType, ScanResult result) {
            handleScanResult(result);
        }

        @Override
        public void onBatchScanResults(List<ScanResult> results) {
            for (ScanResult result : results) {
                handleScanResult(result);
            }
        }

        @Override
        public void onScanFailed(int errorCode) {
            handler.post(() -> {
                Log.w(TAG, "BLE 扫描失败 errorCode=" + errorCode);
                scanning = false;
                handler.removeCallbacks(scanTimeoutTask);
                scanMessage = "扫描失败（错误码 " + errorCode + "）";
                updateScanUi();
            });
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setContentView(buildUi());
        BluetoothManager manager = getSystemService(BluetoothManager.class);
        adapter = manager == null ? null : manager.getAdapter();
        AccessoryService.start(this);
        requestMissingPermissions();
    }

    @Override
    protected void onStart() {
        super.onStart();
        AccessoryStatusStore.addListener(statusListener);
        AccessoryService.start(this);
        // 蓝牙广播由 com.android.bluetooth 进程发出，动态接收方须声明 EXPORTED。
        IntentFilter filter = new IntentFilter();
        filter.addAction(BluetoothAdapter.ACTION_STATE_CHANGED);
        filter.addAction(BluetoothDevice.ACTION_BOND_STATE_CHANGED);
        filter.addAction(BluetoothDevice.ACTION_ACL_CONNECTED);
        filter.addAction(BluetoothDevice.ACTION_ACL_DISCONNECTED);
        registerReceiver(bluetoothReceiver, filter, Context.RECEIVER_EXPORTED);
        receiverRegistered = true;
        rebuildBonded();
        rebuildNearby();
        updateScanUi();
    }

    @Override
    protected void onStop() {
        if (scanning) {
            stopScan("扫描已停止");
        }
        if (receiverRegistered) {
            unregisterReceiver(bluetoothReceiver);
            receiverRegistered = false;
        }
        AccessoryStatusStore.removeListener(statusListener);
        super.onStop();
    }

    @Override
    protected void onDestroy() {
        handler.removeCallbacksAndMessages(null);
        super.onDestroy();
    }

    @Override
    public void onRequestPermissionsResult(
            int requestCode, String[] permissions, int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode != REQUEST_PERMISSIONS) {
            return;
        }
        if (!hasScanPermissions()) {
            scanMessage = "缺少蓝牙权限，请先授权";
        }
        updateScanUi();
        rebuildBonded();
    }

    private View buildUi() {
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(Ui.backgroundColor(this));
        root.setOnApplyWindowInsetsListener((view, insets) -> {
            Insets bars = insets.getInsets(
                    WindowInsets.Type.systemBars()
                            | WindowInsets.Type.displayCutout()
                            | WindowInsets.Type.ime());
            view.setPadding(bars.left, bars.top, bars.right, bars.bottom);
            return WindowInsets.CONSUMED;
        });

        LinearLayout header = new LinearLayout(this);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setGravity(android.view.Gravity.CENTER_VERTICAL);
        int headerPadH = Ui.dp(this, 20);
        int headerPadV = Ui.dp(this, 12);
        header.setPadding(headerPadH, headerPadV, headerPadH, headerPadV);

        TextView title = Ui.text(this, "配件", 24, Ui.primaryText(this), true);
        LinearLayout.LayoutParams titleParams = new LinearLayout.LayoutParams(
                0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
        header.addView(title, titleParams);

        Button settingsButton = new Button(this);
        settingsButton.setText("设置");
        settingsButton.setOnClickListener(v -> startActivity(new Intent(this, SettingsActivity.class)));
        header.addView(settingsButton);
        root.addView(header);

        ScrollView scroll = new ScrollView(this);
        scroll.setFillViewport(true);
        LinearLayout.LayoutParams scrollParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f);
        root.addView(scroll, scrollParams);

        LinearLayout content = new LinearLayout(this);
        content.setOrientation(LinearLayout.VERTICAL);
        int padH = Ui.dp(this, 16);
        content.setPadding(padH, 0, padH, Ui.dp(this, 24));
        scroll.addView(content, new ScrollView.LayoutParams(
                ScrollView.LayoutParams.MATCH_PARENT, ScrollView.LayoutParams.WRAP_CONTENT));

        content.addView(buildIntroCard());

        content.addView(Ui.sectionTitle(this, "已绑定配件"));
        bondedContainer = new LinearLayout(this);
        bondedContainer.setOrientation(LinearLayout.VERTICAL);
        content.addView(bondedContainer);

        LinearLayout scanRow = new LinearLayout(this);
        scanRow.setOrientation(LinearLayout.HORIZONTAL);
        scanRow.setGravity(android.view.Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams scanRowParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        scanRowParams.topMargin = Ui.dp(this, 12);
        scanRowParams.bottomMargin = Ui.dp(this, 4);
        TextView nearbyTitle = Ui.text(this, "附近配件", 14, Ui.secondaryText(this), true);
        scanRow.addView(nearbyTitle, new LinearLayout.LayoutParams(
                0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f));
        scanButton = new Button(this);
        scanButton.setText("开始扫描");
        scanButton.setOnClickListener(v -> toggleScan());
        scanRow.addView(scanButton);
        content.addView(scanRow, scanRowParams);

        scanStatusView = Ui.text(this, scanMessage, 13, Ui.secondaryText(this), false);
        LinearLayout.LayoutParams statusParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        statusParams.bottomMargin = Ui.dp(this, 8);
        content.addView(scanStatusView, statusParams);

        nearbyContainer = new LinearLayout(this);
        nearbyContainer.setOrientation(LinearLayout.VERTICAL);
        content.addView(nearbyContainer);
        return root;
    }

    private View buildIntroCard() {
        LinearLayout card = Ui.card(this);
        card.addView(Ui.text(this, "触控笔", 15, Ui.primaryText(this), true));
        TextView penText = Ui.text(
                this,
                "将笔吸附在平板侧边并保持贴合，再开始扫描并选择 HUAWEI M-Pencil 3。",
                13,
                Ui.secondaryText(this),
                false);
        LinearLayout.LayoutParams textParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        textParams.bottomMargin = Ui.dp(this, 10);
        card.addView(penText, textParams);
        card.addView(Ui.text(this, "键盘", 15, Ui.primaryText(this), true));
        card.addView(Ui.text(
                this,
                "将键盘吸附在平板背面，再开始扫描并选择 HUAWEI MatePad Keyboard。",
                13,
                Ui.secondaryText(this),
                false));
        return card;
    }

    private void rebuildBonded() {
        bondedContainer.removeAllViews();
        List<BluetoothDevice> bondedAccessories = new ArrayList<>();
        if (adapter != null && adapter.isEnabled() && hasPermission(Manifest.permission.BLUETOOTH_CONNECT)) {
            try {
                for (BluetoothDevice device : adapter.getBondedDevices()) {
                    if (AccessoryCatalog.classifyName(device.getName()) != null) {
                        bondedAccessories.add(device);
                    }
                }
            } catch (SecurityException e) {
                Log.w(TAG, "读取已绑定设备缺少 BLUETOOTH_CONNECT", e);
            }
        }
        if (bondedAccessories.isEmpty()) {
            bondedContainer.addView(Ui.text(
                    this,
                    "还没有已绑定的配件。吸附配件后点击开始扫描。",
                    14,
                    Ui.secondaryText(this),
                    false));
            return;
        }
        bondedAccessories.sort((left, right) -> {
            String leftName = safeDeviceName(left);
            String rightName = safeDeviceName(right);
            AccessoryCatalog.Kind leftKind = AccessoryCatalog.classifyName(leftName);
            AccessoryCatalog.Kind rightKind = AccessoryCatalog.classifyName(rightName);
            int kindOrder = Integer.compare(
                    leftKind == null ? 99 : leftKind.ordinal(),
                    rightKind == null ? 99 : rightKind.ordinal());
            if (kindOrder != 0) {
                return kindOrder;
            }
            return String.valueOf(leftName).compareTo(String.valueOf(rightName));
        });
        for (BluetoothDevice device : bondedAccessories) {
            String name = safeDeviceName(device);
            AccessoryCatalog.Kind kind = AccessoryCatalog.classifyName(name);
            AccessoryStatus status = AccessoryStatusStore.get(device.getAddress());
            String label = kind == null ? "配件" : kind.label;
            String title = label + " · " + (name == null ? device.getAddress() : name);
            String subtitle = status == null ? "未连接" : status.summaryText();
            LinearLayout row = Ui.clickableRow(this, title, subtitle);
            row.setOnClickListener(v -> showDeviceDetails(device, kind));
            bondedContainer.addView(row);
        }
    }

    private void rebuildNearby() {
        if (nearbyContainer == null) {
            return;
        }
        nearbyContainer.removeAllViews();
        if (scanResults.isEmpty()) {
            nearbyContainer.addView(Ui.text(
                    this,
                    scanning ? "正在查找附近设备…" : "尚未发现设备，点击开始扫描。",
                    14,
                    Ui.secondaryText(this),
                    false));
            return;
        }
        List<ScannedDevice> list = new ArrayList<>(scanResults.values());
        list.sort(Comparator
                .comparingInt((ScannedDevice item) ->
                        item.kind == null ? 99 : item.kind.ordinal())
                .thenComparing(item -> item.name == null ? "" : item.name));
        for (ScannedDevice item : list) {
            String bondText;
            switch (item.device.getBondState()) {
                case BluetoothDevice.BOND_BONDED:
                    bondText = "已绑定";
                    break;
                case BluetoothDevice.BOND_BONDING:
                    bondText = "配对中";
                    break;
                default:
                    bondText = "未绑定";
                    break;
            }
            String typeLabel = item.kind == null ? "其他设备" : item.kind.label;
            String title = (item.name == null || item.name.isEmpty()) ? "未命名设备" : item.name;
            String subtitle = typeLabel + " · 信号 " + item.rssi + " dBm · " + bondText;
            LinearLayout row = Ui.clickableRow(this, title, subtitle);
            row.setOnClickListener(v -> handleDeviceClick(item));
            nearbyContainer.addView(row);
        }
    }

    private void handleDeviceClick(ScannedDevice item) {
        if (!hasPermission(Manifest.permission.BLUETOOTH_CONNECT)) {
            requestMissingPermissions();
            return;
        }
        int bondState;
        try {
            bondState = item.device.getBondState();
        } catch (SecurityException e) {
            requestMissingPermissions();
            return;
        }
        if (bondState == BluetoothDevice.BOND_BONDED) {
            showDeviceDetails(item.device, item.kind);
            return;
        }
        if (bondState == BluetoothDevice.BOND_BONDING) {
            Toast.makeText(this, "配对进行中，请在系统对话框中确认", Toast.LENGTH_SHORT).show();
            return;
        }
        AccessoryCatalog.Kind kind = item.kind != null
                ? item.kind
                : AccessoryCatalog.classifyName(item.name);
        String guidance = kind != null
                ? kind.guidance
                : "确认设备处于可配对状态，然后开始系统配对。";
        String titleName = item.name == null ? item.device.getAddress() : item.name;
        new AlertDialog.Builder(this)
                .setTitle("配对 " + titleName)
                .setMessage(guidance)
                .setPositiveButton("开始配对", (dialog, which) -> startBond(item.device))
                .setNegativeButton("取消", null)
                .show();
    }

    private void startBond(BluetoothDevice device) {
        try {
            boolean started = device.createBond();
            Log.i(TAG, "createBond " + device.getAddress() + " -> " + started);
            Toast.makeText(
                            this,
                            started ? "已发起配对，请在系统对话框中确认" : "系统未能发起配对",
                            Toast.LENGTH_SHORT)
                    .show();
        } catch (SecurityException e) {
            Log.w(TAG, "createBond 缺少 BLUETOOTH_CONNECT", e);
            requestMissingPermissions();
        }
    }

    private void showDeviceDetails(BluetoothDevice device, AccessoryCatalog.Kind kind) {
        if (!hasPermission(Manifest.permission.BLUETOOTH_CONNECT)) {
            requestMissingPermissions();
            return;
        }
        String name = safeDeviceName(device);
        if (kind == null) {
            kind = AccessoryCatalog.classifyName(name);
        }
        AccessoryStatus status = AccessoryStatusStore.get(device.getAddress());
        StringBuilder message = new StringBuilder();
        message.append("名称：").append(name == null ? "未知" : name).append('\n');
        message.append("地址：").append(device.getAddress()).append('\n');
        message.append("包类型：").append(kind == null ? "其他设备" : kind.label).append('\n');
        message.append("状态：").append(status == null ? "未连接" : status.summaryText());
        if (status != null && !status.inventory.isEmpty()) {
            message.append("\n\nGATT 枚举：\n").append(status.inventory.trim());
        }
        String address = device.getAddress();
        new AlertDialog.Builder(this)
                .setTitle(kind == null ? "设备详情" : kind.label + "详情")
                .setMessage(message.toString())
                .setPositiveButton("重新连接", (dialog, which) ->
                        AccessoryService.requestReconnect(this, address))
                .setNegativeButton("关闭", null)
                .show();
    }

    private String safeDeviceName(BluetoothDevice device) {
        try {
            return device.getName();
        } catch (SecurityException e) {
            return null;
        }
    }

    private void toggleScan() {
        if (scanning) {
            stopScan("扫描已停止");
        } else {
            startScan();
        }
    }

    private void startScan() {
        if (!hasScanPermissions()) {
            requestMissingPermissions();
            return;
        }
        if (adapter == null) {
            scanMessage = "设备没有蓝牙适配器";
            updateScanUi();
            return;
        }
        if (!adapter.isEnabled()) {
            scanMessage = "蓝牙已关闭，请先开启蓝牙";
            updateScanUi();
            try {
                startActivity(new Intent(BluetoothAdapter.ACTION_REQUEST_ENABLE));
            } catch (RuntimeException e) {
                Log.w(TAG, "无法拉起蓝牙开启界面", e);
            }
            return;
        }
        scanner = adapter.getBluetoothLeScanner();
        if (scanner == null) {
            scanMessage = "蓝牙扫描器不可用";
            updateScanUi();
            return;
        }
        scanResults.clear();
        loggedScanDevices.clear();
        rebuildNearby();
        ScanSettings settings = new ScanSettings.Builder()
                .setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY)
                .setReportDelay(0)
                .build();
        try {
            scanner.startScan(null, settings, scanCallback);
        } catch (SecurityException e) {
            Log.w(TAG, "startScan 缺少蓝牙权限", e);
            scanMessage = "缺少蓝牙权限，请先授权";
            updateScanUi();
            return;
        }
        scanning = true;
        scanMessage = "正在扫描附近的 BLE 配件…";
        handler.removeCallbacks(scanTimeoutTask);
        handler.postDelayed(scanTimeoutTask, SCAN_TIMEOUT_MS);
        Log.i(TAG, "BLE 扫描开始");
        updateScanUi();
    }

    private void stopScan(String message) {
        handler.removeCallbacks(scanTimeoutTask);
        boolean wasScanning = scanning;
        scanning = false;
        if (wasScanning && scanner != null) {
            try {
                scanner.stopScan(scanCallback);
            } catch (SecurityException e) {
                Log.w(TAG, "stopScan 缺少蓝牙权限", e);
            }
        }
        if (wasScanning || message != null) {
            scanMessage = message == null ? "点击开始扫描附近的配件" : message;
        }
        Log.i(TAG, "BLE 扫描停止: " + scanMessage);
        updateScanUi();
    }

    private void handleScanResult(ScanResult result) {
        if (Looper.myLooper() != Looper.getMainLooper()) {
            handler.post(() -> handleScanResult(result));
            return;
        }
        BluetoothDevice device = result.getDevice();
        String name = result.getScanRecord() == null
                ? null
                : result.getScanRecord().getDeviceName();
        if (name == null || name.isEmpty()) {
            name = safeDeviceName(device);
        }
        if (name == null || name.isEmpty()) {
            return;
        }
        String address = device.getAddress();
        if (!loggedScanDevices.contains(address)) {
            loggedScanDevices.add(address);
            Log.i(TAG, "扫描结果 " + address + " name=" + name
                    + " rssi=" + result.getRssi()
                    + " " + AccessoryCatalog.describe(result.getScanRecord()));
        }
        AccessoryCatalog.Kind kind = AccessoryCatalog.classifyName(name);
        ScannedDevice existing = scanResults.get(address);
        if (existing == null) {
            scanResults.put(address, new ScannedDevice(
                    device, name, kind, result.getRssi(), System.currentTimeMillis()));
        } else {
            existing.rssi = result.getRssi();
            existing.lastSeen = System.currentTimeMillis();
        }
        if (!nearbyRefreshPending) {
            nearbyRefreshPending = true;
            handler.postDelayed(nearbyRefreshTask, 250);
        }
    }

    private void updateScanUi() {
        if (scanButton == null || scanStatusView == null) {
            return;
        }
        scanButton.setText(scanning ? "停止扫描" : "开始扫描");
        if (adapter == null) {
            scanStatusView.setText("设备没有蓝牙适配器");
        } else if (!hasScanPermissions()) {
            scanStatusView.setText("缺少蓝牙权限，请先授权");
        } else if (!adapter.isEnabled()) {
            scanStatusView.setText("蓝牙已关闭，请先开启蓝牙");
        } else {
            scanStatusView.setText(scanMessage);
        }
        scanStatusView.setTextColor(Ui.secondaryText(this));
    }

    private boolean hasScanPermissions() {
        return hasPermission(Manifest.permission.BLUETOOTH_SCAN)
                && hasPermission(Manifest.permission.BLUETOOTH_CONNECT)
                && hasPermission(Manifest.permission.ACCESS_FINE_LOCATION);
    }

    private boolean hasPermission(String permission) {
        return checkSelfPermission(permission) == PackageManager.PERMISSION_GRANTED;
    }

    private void requestMissingPermissions() {
        List<String> missing = new ArrayList<>();
        for (String permission : REQUIRED_PERMISSIONS) {
            if (!hasPermission(permission)) {
                missing.add(permission);
            }
        }
        if (!missing.isEmpty()) {
            requestPermissions(missing.toArray(new String[0]), REQUEST_PERMISSIONS);
        }
    }
}
