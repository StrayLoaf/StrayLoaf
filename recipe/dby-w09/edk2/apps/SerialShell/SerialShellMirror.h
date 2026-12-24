/* SPDX-License-Identifier: BSD-2-Clause-Patent */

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
