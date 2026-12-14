#!/usr/bin/python3
"""保持 HUAWEI M-Pencil 3 的厂商通知订阅。

笔在连接后约 8 秒内如果没有看到厂商特征 fe42 的通知订阅，就会主动
断开（reason 0x13）。订阅建立后连接可以长期保持。重连会销毁并重建
GATT 对象，因此这里每秒确认一次订阅状态，断线期间静默重试。
"""

import time

import gi

gi.require_version("Gio", "2.0")
# require_version 先于导入执行，导入语句因此不能上移到模块顶部
from gi.repository import Gio  # noqa: E402

# 笔的公共地址固定，BlueZ 导出的厂商服务与特征序号在该固件上保持不变。
CHAR_PATH = "/org/bluez/hci0/dev_70_61_EE_E6_9A_43/service0028/char002b"


def start_notify(bus):
    try:
        bus.call_sync(
            "org.bluez",
            CHAR_PATH,
            "org.bluez.GattCharacteristic1",
            "StartNotify",
            None,
            None,
            Gio.DBusCallFlags.NONE,
            1000,
            None,
        )
        return True
    except Exception:  # noqa: BLE001
        return False


def main():
    bus = Gio.bus_get_sync(Gio.BusType.SYSTEM, None)
    enabled = None
    while True:
        current = start_notify(bus)
        if current != enabled:
            print("notify " + ("enabled" if current else "pending"), flush=True)
            enabled = current
        time.sleep(1.0)


if __name__ == "__main__":
    main()
