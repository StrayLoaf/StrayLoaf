import QtQuick
import QtQuick.Layouts
import org.kde.kirigamiaddons.formcard as FormCard
import org.kde.plasma.workspace.dbus as DBus

ColumnLayout {
    id: view

    property var state: ({})
    property bool busy: false
    property bool syncing: false
    property string statusText: ""
    property var keyBindings: ({ comboVolumeDown: "", comboVolumeUp: "" })
    property bool keySyncing: false
    property string customVolumeDown: ""
    property string customVolumeUp: ""
    property string screenshotCommand: "spectacle -b -f"
    property string powerMenuCommand: "qdbus6 org.kde.LogoutPrompt /LogoutPrompt org.kde.LogoutPrompt.promptAll"
    readonly property var keyActionLabels: ["无动作", "截屏", "电源菜单", "自定义命令"]
    property var lidSettings: ({ action: "suspend", delayMinutes: 5 })
    property bool lidSyncing: false
    readonly property var lidActionValues: ["suspend", "screen_off", "ignore"]
    readonly property var lidActionLabels: ["熄屏并挂起", "仅熄屏", "不处理"]
    readonly property var lidDelayValues: [0, 1, 2, 5, 10, 15, 30, 60]
    readonly property var lidDelayLabels: ["立即", "1 分钟", "2 分钟", "5 分钟", "10 分钟", "15 分钟", "30 分钟", "60 分钟"]
    property var wifiMac: ({ mode: "dynamic", address: "", currentAddress: "" })
    property bool wifiSyncing: false
    property var keyboardSettings: ({ linkage: true, present: false })
    property bool keyboardSyncing: false

    Layout.fillWidth: true
    spacing: 0

    function reportError(message) {
        statusText = message;
        console.warn("loaf-tablet:", message);
    }

    function call(member, arguments, onSuccess, onError) {
        const pending = DBus.SessionBus.asyncCall({
            service: "org.loaf.Tablet",
            path: "/org/loaf/Tablet",
            iface: "org.loaf.Tablet1",
            member: member,
            arguments: arguments || []
        });
        pending.finished.connect(() => {
            const failed = pending.isError;
            const value = pending.value;
            const message = failed ? pending.error.message : "";
            pending.destroy();
            if (failed) {
                if (onError) {
                    onError(message);
                } else {
                    view.reportError(message);
                }
                return;
            }
            view.statusText = "";
            if (onSuccess && value !== undefined) {
                onSuccess(value);
            } else if (onSuccess) {
                onSuccess();
            }
        });
    }

    function applyState(next) {
        syncing = true;
        state = next;
        autoRotateSwitch.checked = next.autoRotate === "always" || next.autoRotate === "automatic";
        autoBrightnessSwitch.checked = next.autoBrightness === true;
        syncing = false;
    }

    function refresh() {
        call("GetState", [], (value) => {
            try {
                view.applyState(JSON.parse(value));
            } catch (error) {
                view.reportError("状态解析失败：" + error);
            }
        });
    }

    function keyActionIndex(command) {
        if (!command) {
            return 0;
        }
        if (command === screenshotCommand) {
            return 1;
        }
        if (command === powerMenuCommand) {
            return 2;
        }
        return 3;
    }

    function keyActionCommand(index, custom) {
        switch (index) {
        case 0: return "";
        case 1: return screenshotCommand;
        case 2: return powerMenuCommand;
        default: return custom;
        }
    }

    function applyKeyBindings(bindings) {
        keySyncing = true;
        keyBindings = bindings || ({ comboVolumeDown: "", comboVolumeUp: "" });
        const presets = keyBindings.presets || ({});
        if (presets.screenshot) {
            screenshotCommand = presets.screenshot;
        }
        if (presets.powerMenu) {
            powerMenuCommand = presets.powerMenu;
        }
        const down = keyBindings.comboVolumeDown || "";
        const up = keyBindings.comboVolumeUp || "";
        const downIndex = keyActionIndex(down);
        const upIndex = keyActionIndex(up);
        volumeDownCombo.currentIndex = downIndex;
        volumeUpCombo.currentIndex = upIndex;
        if (downIndex === 3) {
            customVolumeDown = down;
            if (!volumeDownCustom.fieldActiveFocus) {
                volumeDownCustom.text = down;
            }
        }
        if (upIndex === 3) {
            customVolumeUp = up;
            if (!volumeUpCustom.fieldActiveFocus) {
                volumeUpCustom.text = up;
            }
        }
        keySyncing = false;
    }

    function refreshKeyBindings() {
        call("GetKeyBindings", [], (value) => {
            try {
                view.applyKeyBindings(JSON.parse(value));
            } catch (error) {
                view.reportError("按键配置解析失败：" + error);
            }
        });
    }

    function saveKeyBindings() {
        if (busy) {
            return;
        }
        const downIndex = volumeDownCombo.currentIndex;
        const upIndex = volumeUpCombo.currentIndex;
        const down = downIndex === 3 && !customVolumeDown
            ? (keyBindings.comboVolumeDown || "")
            : keyActionCommand(downIndex, customVolumeDown);
        const up = upIndex === 3 && !customVolumeUp
            ? (keyBindings.comboVolumeUp || "")
            : keyActionCommand(upIndex, customVolumeUp);
        busy = true;
        call("SetKeyBindings", [new DBus.string(JSON.stringify({
            comboVolumeDown: down,
            comboVolumeUp: up
        }))],
            () => { busy = false; refreshKeyBindings(); },
            (message) => { busy = false; reportError(message); });
    }

    function indexOfValue(values, value) {
        const index = values.indexOf(value);
        return index >= 0 ? index : 0;
    }

    function applyLidSettings(settings) {
        lidSyncing = true;
        lidSettings = settings || ({ action: "suspend", delayMinutes: 5 });
        lidActionCombo.currentIndex = indexOfValue(lidActionValues, lidSettings.action);
        lidDelayCombo.currentIndex = indexOfValue(lidDelayValues, lidSettings.delayMinutes);
        lidSyncing = false;
    }

    function refreshLidSettings() {
        call("GetLidSettings", [], (value) => {
            try {
                view.applyLidSettings(JSON.parse(value));
            } catch (error) {
                view.reportError("合盖配置解析失败：" + error);
            }
        });
    }

    function saveLidSettings() {
        if (busy || lidSyncing) {
            return;
        }
        busy = true;
        call("SetLidSettings", [new DBus.string(JSON.stringify({
            action: view.lidActionValues[lidActionCombo.currentIndex],
            delayMinutes: view.lidDelayValues[lidDelayCombo.currentIndex]
        }))],
            () => { busy = false; refreshLidSettings(); },
            (message) => { busy = false; reportError(message); });
    }

    function applyWifiMac(settings) {
        wifiSyncing = true;
        wifiMac = settings || ({ mode: "dynamic", address: "", currentAddress: "" });
        fixedMacSwitch.checked = wifiMac.mode === "fixed";
        if (!fixedMacField.fieldActiveFocus) {
            fixedMacField.text = wifiMac.address || "";
        }
        wifiSyncing = false;
    }

    function refreshWifiMac() {
        call("GetWifiMac", [], (value) => {
            try {
                view.applyWifiMac(JSON.parse(value));
            } catch (error) {
                view.reportError("Wi-Fi 地址配置解析失败：" + error);
            }
        });
    }

    function saveWifiMac() {
        if (busy || wifiSyncing) {
            return;
        }
        const mode = fixedMacSwitch.checked ? "fixed" : "dynamic";
        const address = mode === "fixed"
            ? fixedMacField.text
            : (wifiMac.address || "");
        busy = true;
        call("SetWifiMac", [new DBus.string(JSON.stringify({ mode: mode, address: address }))],
            () => { busy = false; refreshWifiMac(); },
            (message) => { busy = false; reportError(message); });
    }

    function toggleWifiMac(enabled) {
        if (enabled && !fixedMacField.text) {
            fixedMacField.text = wifiMac.currentAddress || "";
        }
        saveWifiMac();
    }

    function applyKeyboardSettings(settings) {
        keyboardSyncing = true;
        keyboardSettings = settings || ({ linkage: true, present: false });
        keyboardLinkageSwitch.checked = keyboardSettings.linkage !== false;
        keyboardSyncing = false;
    }

    function refreshKeyboardSettings() {
        call("GetKeyboardSettings", [], (value) => {
            try {
                view.applyKeyboardSettings(JSON.parse(value));
            } catch (error) {
                view.reportError("虚拟键盘配置解析失败：" + error);
            }
        });
    }

    function saveKeyboardSettings() {
        if (busy || keyboardSyncing) {
            return;
        }
        busy = true;
        call("SetKeyboardSettings", [new DBus.string(JSON.stringify({
            linkage: keyboardLinkageSwitch.checked
        }))],
            () => { busy = false; refreshKeyboardSettings(); },
            (message) => { busy = false; reportError(message); });
    }

    function setAutoRotate(enabled) {
        busy = true;
        call("SetAutoRotate", [new DBus.bool(enabled)],
            () => { busy = false; refresh(); },
            (message) => { busy = false; reportError(message); });
    }

    function setAutoBrightness(enabled) {
        busy = true;
        call("SetAutoBrightness", [new DBus.bool(enabled)],
            () => { busy = false; refresh(); },
            (message) => { busy = false; reportError(message); });
    }

    function rotate(orientation) {
        busy = true;
        call("Rotate", [new DBus.string(orientation)],
            () => { busy = false; refresh(); },
            (message) => { busy = false; reportError(message); });
    }

    function rotationLabel(rotation) {
        switch (rotation) {
        case "normal": return "竖屏";
        case "inverted": return "竖屏（倒置）";
        case "right": return "横屏";
        case "left": return "横屏（反向）";
        default: return "未知";
        }
    }

    function policyLabel(policy) {
        switch (policy) {
        case "never": return "关闭";
        case "automatic": return "仅平板模式";
        case "always": return "开启";
        default: return "未知";
        }
    }

    function brightnessLabel(value) {
        if (value === null || value === undefined) {
            return "不可用";
        }
        return value ? "已开启" : "已关闭";
    }

    Component.onCompleted: {
        refresh();
        refreshKeyBindings();
        refreshLidSettings();
        refreshWifiMac();
        refreshKeyboardSettings();
    }

    Timer {
        interval: 2000
        running: true
        repeat: true
        onTriggered: if (!view.busy) {
            view.refresh();
            view.refreshWifiMac();
            view.refreshKeyboardSettings();
        }
    }

    FormCard.FormHeader {
        Layout.fillWidth: true
        title: "屏幕旋转"
    }

    FormCard.FormCard {
        Layout.fillWidth: true
        FormCard.FormSwitchDelegate {
            id: autoRotateSwitch
            text: "自动旋转"
            description: "跟随加速度计调整屏幕方向"
            enabled: !view.busy
            onToggled: if (!view.syncing) view.setAutoRotate(checked)
        }
    }

    FormCard.FormCard {
        Layout.fillWidth: true
        FormCard.FormButtonDelegate {
            text: "横屏"
            icon.name: "object-rotate-right"
            enabled: !view.busy
            onClicked: view.rotate("right")
        }
        FormCard.FormDelegateSeparator {}
        FormCard.FormButtonDelegate {
            text: "竖屏"
            icon.name: "object-rotate-left"
            enabled: !view.busy
            onClicked: view.rotate("normal")
        }
        FormCard.FormDelegateSeparator {}
        FormCard.FormButtonDelegate {
            text: "竖屏（倒置）"
            icon.name: "object-rotate-left"
            enabled: !view.busy
            onClicked: view.rotate("inverted")
        }
    }

    FormCard.FormHeader {
        Layout.fillWidth: true
        title: "亮度"
    }

    FormCard.FormCard {
        Layout.fillWidth: true
        FormCard.FormSwitchDelegate {
            id: autoBrightnessSwitch
            text: "自动适应环境亮度"
            description: "使用环境光传感器调整背光，手动调整会记录为偏移"
            enabled: !view.busy && view.state.autoBrightness !== null
            onToggled: if (!view.syncing) view.setAutoBrightness(checked)
        }
    }

    FormCard.FormHeader {
        Layout.fillWidth: true
        title: "虚拟键盘"
    }

    FormCard.FormCard {
        Layout.fillWidth: true
        FormCard.FormSwitchDelegate {
            id: keyboardLinkageSwitch
            text: "联动物理键盘"
            description: "接入物理键盘或吸附磁吸键盘时不再自动弹出虚拟键盘"
            enabled: !view.busy
            onToggled: if (!view.keyboardSyncing) view.saveKeyboardSettings()
        }
        FormCard.FormDelegateSeparator {}
        FormCard.FormTextDelegate {
            text: "物理键盘"
            description: view.keyboardSettings.present ? "已接入" : "未接入"
        }
    }

    FormCard.FormHeader {
        Layout.fillWidth: true
        title: "保护盖"
    }

    FormCard.FormCard {
        Layout.fillWidth: true
        FormCard.FormComboBoxDelegate {
            id: lidActionCombo
            text: "合盖动作"
            description: "合盖时立即关闭显示，可再按延迟挂起"
            model: view.lidActionLabels
            enabled: !view.busy
            onActivated: view.saveLidSettings()
        }
        FormCard.FormDelegateSeparator {
            visible: lidActionCombo.currentIndex === 0
        }
        FormCard.FormComboBoxDelegate {
            id: lidDelayCombo
            text: "挂起延迟"
            description: "合盖后等待该时间再进入休眠"
            model: view.lidDelayLabels
            visible: lidActionCombo.currentIndex === 0
            enabled: !view.busy
            onActivated: view.saveLidSettings()
        }
    }

    FormCard.FormHeader {
        Layout.fillWidth: true
        title: "无线网络"
    }

    FormCard.FormCard {
        Layout.fillWidth: true
        FormCard.FormSwitchDelegate {
            id: fixedMacSwitch
            text: "固定 MAC 地址"
            description: "关闭时使用驱动每次启动生成的地址"
            enabled: !view.busy
            onToggled: if (!view.wifiSyncing) view.toggleWifiMac(checked)
        }
        FormCard.FormDelegateSeparator {
            visible: fixedMacSwitch.checked
        }
        FormCard.FormTextFieldDelegate {
            id: fixedMacField
            visible: fixedMacSwitch.checked
            label: "MAC 地址"
            placeholderText: "aa:bb:cc:dd:ee:ff"
            enabled: !view.busy
            onEditingFinished: if (!view.wifiSyncing) view.saveWifiMac()
        }
    }

    FormCard.FormHeader {
        Layout.fillWidth: true
        title: "按键"
    }

    FormCard.FormCard {
        Layout.fillWidth: true
        FormCard.FormTextDelegate {
            text: "电源键"
            description: "短按开关屏幕；按住 2.5 秒弹出离开对话框，继续按住到 7 秒强制重启"
        }
        FormCard.FormDelegateSeparator {}
        FormCard.FormComboBoxDelegate {
            id: volumeDownCombo
            text: "电源 + 音量减"
            description: "默认截屏，组合键不会改变音量"
            model: view.keyActionLabels
            enabled: !view.busy
            onActivated: if (!view.keySyncing) view.saveKeyBindings()
        }
        FormCard.FormDelegateSeparator {}
        FormCard.FormComboBoxDelegate {
            id: volumeUpCombo
            text: "电源 + 音量加"
            description: "默认无动作"
            model: view.keyActionLabels
            enabled: !view.busy
            onActivated: if (!view.keySyncing) view.saveKeyBindings()
        }
    }

    FormCard.FormCard {
        Layout.fillWidth: true
        visible: volumeDownCombo.currentIndex === 3
        FormCard.FormTextFieldDelegate {
            id: volumeDownCustom
            label: "音量减自定义命令"
            placeholderText: "以会话用户的 shell 执行"
            enabled: !view.busy
            onEditingFinished: {
                if (view.keySyncing) {
                    return;
                }
                view.customVolumeDown = text;
                view.saveKeyBindings();
            }
        }
    }

    FormCard.FormCard {
        Layout.fillWidth: true
        visible: volumeUpCombo.currentIndex === 3
        FormCard.FormTextFieldDelegate {
            id: volumeUpCustom
            label: "音量加自定义命令"
            placeholderText: "以会话用户的 shell 执行"
            enabled: !view.busy
            onEditingFinished: {
                if (view.keySyncing) {
                    return;
                }
                view.customVolumeUp = text;
                view.saveKeyBindings();
            }
        }
    }

    FormCard.FormHeader {
        Layout.fillWidth: true
        title: "状态"
    }

    FormCard.FormCard {
        Layout.fillWidth: true
        FormCard.FormTextDelegate {
            text: "当前方向"
            description: view.rotationLabel(view.state.rotation)
        }
        FormCard.FormDelegateSeparator {}
        FormCard.FormTextDelegate {
            text: "自动旋转策略"
            description: view.policyLabel(view.state.autoRotate)
        }
        FormCard.FormDelegateSeparator {}
        FormCard.FormTextDelegate {
            text: "自动亮度"
            description: view.brightnessLabel(view.state.autoBrightness)
        }
        FormCard.FormDelegateSeparator {}
        FormCard.FormTextDelegate {
            text: "缩放"
            description: view.state.scale ? Math.round(view.state.scale * 100) + "%" : "未知"
        }
        FormCard.FormDelegateSeparator {}
        FormCard.FormTextDelegate {
            text: "Wi-Fi MAC"
            description: view.wifiMac.currentAddress || "未知"
        }
    }

    FormCard.FormCard {
        Layout.fillWidth: true
        visible: view.statusText.length > 0
        FormCard.FormTextDelegate {
            text: "操作失败"
            description: view.statusText
        }
    }
}
