/** @file
  串口调试 Shell 的屏幕镜像：把 Shell 的 ConOut 同时画到 GOP 帧缓冲上。

  SerialShell 把 Shell 的输出写进 USB ACM 终端给主机看；本模块把同一份文本按
  两倍字模画在平板上，现场因此能同时看到主机输入的命令与 Shell 的返回。屏幕
  不参与 Shell 的输入输出，镜像只读不写。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef SERIAL_SHELL_MIRROR_H_
#define SERIAL_SHELL_MIRROR_H_

#include <Uefi.h>

EFI_STATUS
SerialShellMirrorInit (
  VOID
  );

VOID
SerialShellMirrorShutdown (
  VOID
  );

EFI_STATUS
SerialShellMirrorStart (
  IN UINTN  Columns,
  IN UINTN  Rows
  );

BOOLEAN
SerialShellMirrorGeometry (
  OUT UINTN  *Columns,
  OUT UINTN  *Rows
  );

VOID
SerialShellMirrorOutput (
  IN CONST CHAR16  *String
  );

VOID
SerialShellMirrorSetAttribute (
  IN UINTN  Attribute
  );

VOID
SerialShellMirrorClear (
  VOID
  );

VOID
SerialShellMirrorSetCursor (
  IN UINTN  Column,
  IN UINTN  Row
  );

VOID
SerialShellMirrorEnableCursor (
  IN BOOLEAN  Visible
  );

#endif
