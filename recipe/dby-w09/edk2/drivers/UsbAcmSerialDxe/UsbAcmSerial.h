/** @file
  USB CDC-ACM 串口的共享标识：串口句柄设备路径上的厂商节点 GUID。

  UsbAcmSerialDxe 把这段厂商节点放在串口句柄的最前面，TerminalDxe 在其后追加
  UART 与终端节点。按 GUID 定位串口与终端的有两处：串口驱动自己与 SerialShell
  应用。两处取同一个宏，改 GUID 时只改这一份。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef USB_ACM_SERIAL_H_
#define USB_ACM_SERIAL_H_

#define USB_ACM_VENDOR_GUID \
  { 0x2f4e8d61, 0x9b3a, 0x4c07, { 0x8d, 0x52, 0x6e, 0x91, 0x3a, 0xc4, 0x07, 0x5b } }

#endif
