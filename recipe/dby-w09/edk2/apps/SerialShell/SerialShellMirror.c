/* SPDX-License-Identifier: BSD-2-Clause-Patent */

#include <PiDxe.h>
#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/HiiFont.h>

#include "SerialShellMirror.h"

#define MIRROR_GLYPH_WIDTH   8
#define MIRROR_GLYPH_HEIGHT  19
#define MIRROR_SCALE         2
#define MIRROR_MAX_COLUMNS   200
#define MIRROR_MAX_ROWS      100
#define MIRROR_FIRST_CHAR    0x20
#define MIRROR_LAST_CHAR     0x7E

typedef struct {
  CHAR16    Char;
  UINT8     Attribute;
} MIRROR_CELL;

STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL  *mGop;
STATIC EFI_HII_FONT_PROTOCOL         *mFont;
STATIC UINT8                         *mFrameBuffer;
STATIC UINTN                         mFrameWidth;
STATIC UINTN                         mFrameHeight;
STATIC UINTN                         mStride;
STATIC UINTN                         mFrameBufferSize;
STATIC UINT8                         *mBackup;
STATIC UINTN                         mBackupSize;
STATIC MIRROR_CELL                   *mGrid;
STATIC UINTN                         mColumns;
STATIC UINTN                         mRows;
STATIC UINTN                         mScale;
STATIC UINTN                         mCellWidth;
STATIC UINTN                         mCellHeight;
STATIC UINTN                         mOriginX;
STATIC UINTN                         mOriginY;
STATIC UINTN                         mCursorX;
STATIC UINTN                         mCursorY;
STATIC UINTN                         mDrawnX;
STATIC UINTN                         mDrawnY;
STATIC BOOLEAN                       mCursorVisible;
STATIC BOOLEAN                       mCursorDrawn;
STATIC UINT8                         mAttribute;
STATIC BOOLEAN                       mDirty;
STATIC UINTN                         mDirtyX0;
STATIC UINTN                         mDirtyY0;
STATIC UINTN                         mDirtyX1;
STATIC UINTN                         mDirtyY1;
STATIC BOOLEAN                       mSwapRedBlue;
STATIC UINT8  mGlyphs[MIRROR_LAST_CHAR - MIRROR_FIRST_CHAR + 1][MIRROR_GLYPH_HEIGHT];

STATIC CONST UINT32  mPalette[16] = {
  0x000000, 0x0000AA, 0x00AA00, 0x00AAAA,
  0xAA0000, 0xAA00AA, 0xAA5500, 0xAAAAAA,
  0x555555, 0x5555FF, 0x55FF55, 0x55FFFF,
  0xFF5555, 0xFF55FF, 0xFFFF55, 0xFFFFFF
};

STATIC
UINT32
MirrorForeground (
  VOID
  )
{
  return mPalette[mAttribute & 0x0F];
}

STATIC
UINT32
MirrorBackground (
  VOID
  )
{
  return mPalette[(mAttribute >> 4) & 0x0F];
}

STATIC
UINT32
MirrorColor (
  IN UINT32  Color
  )
{
  if (!mSwapRedBlue) {
    return Color;
  }

  return ((Color & 0xFF) << 16) | (Color & 0xFF00) | ((Color >> 16) & 0xFF);
}

STATIC
VOID
MirrorMarkDirty (
  IN UINTN  X,
  IN UINTN  Y,
  IN UINTN  Width,
  IN UINTN  Height
  )
{
  UINTN  X1;
  UINTN  Y1;

  if ((mFrameBuffer == NULL) || (Width == 0) || (Height == 0)) {
    return;
  }

  if ((X >= mFrameWidth) || (Y >= mFrameHeight)) {
    return;
  }

  X1 = MIN (X + Width, mFrameWidth) - 1;
  Y1 = MIN (Y + Height, mFrameHeight) - 1;
  if (!mDirty) {
    mDirtyX0 = X;
    mDirtyY0 = Y;
    mDirtyX1 = X1;
    mDirtyY1 = Y1;
    mDirty   = TRUE;
    return;
  }

  if (X < mDirtyX0) {
    mDirtyX0 = X;
  }

  if (Y < mDirtyY0) {
    mDirtyY0 = Y;
  }

  if (X1 > mDirtyX1) {
    mDirtyX1 = X1;
  }

  if (Y1 > mDirtyY1) {
    mDirtyY1 = Y1;
  }
}

STATIC
VOID
MirrorFlushDirty (
  VOID
  )
{
  UINTN  Start;
  UINTN  End;
  UINTN  Limit;

  if (!mDirty || (mFrameBuffer == NULL)) {
    return;
  }

  Start = (UINTN)mFrameBuffer + mDirtyY0 * mStride + mDirtyX0 * sizeof (UINT32);
  End   = (UINTN)mFrameBuffer + mDirtyY1 * mStride + (mDirtyX1 + 1) * sizeof (UINT32);
  Limit = (UINTN)mFrameBuffer + mFrameBufferSize;
  if (End > Limit) {
    End = Limit;
  }

  /* 帧缓冲采用回写缓存，维护范围按 64 字节缓存行对齐 */
  Start &= ~(UINTN)0x3F;
  End    = (End + 0x3F) & ~(UINTN)0x3F;
  if (End > Limit) {
    End = Limit;
  }

  if (End > Start) {
    WriteBackDataCacheRange ((VOID *)Start, End - Start);
  }

  mDirty = FALSE;
}

STATIC
VOID
MirrorFill (
  IN UINTN  X,
  IN UINTN  Y,
  IN UINTN  Width,
  IN UINTN  Height,
  IN UINT32 Color
  )
{
  UINTN   Row;
  UINTN   Column;
  UINT32  *Line;

  if (mFrameBuffer == NULL) {
    return;
  }

  Color = MirrorColor (Color);
  MirrorMarkDirty (X, Y, Width, Height);

  if ((X >= mFrameWidth) || (Y >= mFrameHeight)) {
    return;
  }

  for (Row = 0; Row < Height; Row++) {
    if ((Y + Row) >= mFrameHeight) {
      break;
    }

    Line = (UINT32 *)(mFrameBuffer + (Y + Row) * mStride + X * sizeof (UINT32));
    for (Column = 0; Column < Width; Column++) {
      if ((X + Column) >= mFrameWidth) {
        break;
      }

      Line[Column] = Color;
    }
  }
}

STATIC
VOID
MirrorDrawGlyph (
  IN UINTN   Column,
  IN UINTN   Row,
  IN CHAR16  Char,
  IN UINT8   Attribute
  )
{
  UINTN   CellX;
  UINTN   CellY;
  UINTN   X;
  UINTN   Y;
  UINT8   *Glyph;
  UINT32  Foreground;
  UINT32  Background;

  CellX      = mOriginX + Column * mCellWidth;
  CellY      = mOriginY + Row * mCellHeight;
  Foreground = mPalette[Attribute & 0x0F];
  Background = mPalette[(Attribute >> 4) & 0x0F];

  MirrorFill (CellX, CellY, mCellWidth, mCellHeight, Background);

  if ((Char < MIRROR_FIRST_CHAR) || (Char > MIRROR_LAST_CHAR)) {
    Char = L'?';
  }

  Glyph = mGlyphs[Char - MIRROR_FIRST_CHAR];
  for (Y = 0; Y < MIRROR_GLYPH_HEIGHT; Y++) {
    for (X = 0; X < MIRROR_GLYPH_WIDTH; X++) {
      if ((Glyph[Y] & (0x80 >> X)) == 0) {
        continue;
      }

      MirrorFill (
        CellX + X * mScale,
        CellY + Y * mScale,
        mScale,
        mScale,
        Foreground
        );
    }
  }
}

STATIC
VOID
MirrorEraseCursor (
  VOID
  )
{
  if (!mCursorDrawn) {
    return;
  }

  MirrorDrawGlyph (
    mDrawnX,
    mDrawnY,
    mGrid[mDrawnY * mColumns + mDrawnX].Char,
    mGrid[mDrawnY * mColumns + mDrawnX].Attribute
    );
  mCursorDrawn = FALSE;
}

STATIC
VOID
MirrorDrawCursor (
  VOID
  )
{
  UINTN   CellX;
  UINTN   CellY;
  UINT32  Foreground;

  if (!mCursorVisible || (mGrid == NULL)) {
    return;
  }

  CellX      = mOriginX + mCursorX * mCellWidth;
  CellY      = mOriginY + mCursorY * mCellHeight;
  Foreground = MirrorForeground ();
  MirrorFill (
    CellX,
    CellY + mCellHeight - 2 * mScale,
    mCellWidth,
    2 * mScale,
    Foreground
    );
  mDrawnX      = mCursorX;
  mDrawnY      = mCursorY;
  mCursorDrawn = TRUE;
}

STATIC
VOID
MirrorScroll (
  VOID
  )
{
  UINTN  AreaWidth;
  UINTN  AreaHeight;
  UINTN  Row;
  UINTN  Bytes;

  AreaWidth  = mColumns * mCellWidth;
  AreaHeight = mRows * mCellHeight;
  Bytes      = AreaWidth * sizeof (UINT32);

  MirrorMarkDirty (mOriginX, mOriginY, AreaWidth, AreaHeight);

  for (Row = 0; Row + mCellHeight < AreaHeight; Row++) {
    gBS->CopyMem (
           mFrameBuffer + (mOriginY + Row) * mStride + mOriginX * sizeof (UINT32),
           mFrameBuffer + (mOriginY + Row + mCellHeight) * mStride + mOriginX * sizeof (UINT32),
           Bytes
           );
  }

  MirrorFill (
    mOriginX,
    mOriginY + AreaHeight - mCellHeight,
    AreaWidth,
    mCellHeight,
    MirrorBackground ()
    );

  CopyMem (mGrid, mGrid + mColumns, (mRows - 1) * mColumns * sizeof (MIRROR_CELL));
  ZeroMem (mGrid + (mRows - 1) * mColumns, mColumns * sizeof (MIRROR_CELL));
}

STATIC
VOID
MirrorNewLine (
  VOID
  )
{
  if (mCursorY + 1 < mRows) {
    mCursorY++;
    return;
  }

  MirrorScroll ();
}

STATIC
VOID
MirrorPutChar (
  IN CHAR16  Char
  )
{
  mGrid[mCursorY * mColumns + mCursorX].Char      = Char;
  mGrid[mCursorY * mColumns + mCursorX].Attribute = mAttribute;
  MirrorDrawGlyph (mCursorX, mCursorY, Char, mAttribute);

  if (mCursorX + 1 < mColumns) {
    mCursorX++;
  } else {
    mCursorX = 0;
    MirrorNewLine ();
  }
}

STATIC
VOID
MirrorLoadGlyph (
  IN CHAR16  Char,
  IN UINT8   *Mask
  )
{
  EFI_STATUS                      Status;
  EFI_IMAGE_OUTPUT                *Image;
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL   *Pixel;
  UINTN                           X;
  UINTN                           Y;

  Image = NULL;
  Status = mFont->GetGlyph (mFont, Char, NULL, &Image, NULL);
  if (EFI_ERROR (Status) || (Image == NULL) || (Image->Image.Bitmap == NULL)) {
    if (Image != NULL) {
      FreePool (Image);
    }

    return;
  }

  for (Y = 0; (Y < MIRROR_GLYPH_HEIGHT) && (Y < Image->Height); Y++) {
    for (X = 0; (X < MIRROR_GLYPH_WIDTH) && (X < Image->Width); X++) {
      Pixel = &Image->Image.Bitmap[Y * Image->Width + X];
      if ((Pixel->Red != 0) || (Pixel->Green != 0) || (Pixel->Blue != 0)) {
        Mask[Y] |= (UINT8)(0x80 >> X);
      }
    }
  }

  FreePool (Image->Image.Bitmap);
  FreePool (Image);
}

STATIC
VOID
MirrorLoadGlyphs (
  VOID
  )
{
  UINTN  Char;

  for (Char = MIRROR_FIRST_CHAR; Char <= MIRROR_LAST_CHAR; Char++) {
    MirrorLoadGlyph ((CHAR16)Char, mGlyphs[Char - MIRROR_FIRST_CHAR]);
  }
}

EFI_STATUS
SerialShellMirrorInit (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       Size;

  Status = gBS->LocateProtocol (
                  &gEfiGraphicsOutputProtocolGuid,
                  NULL,
                  (VOID **)&mGop
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->LocateProtocol (
                  &gEfiHiiFontProtocolGuid,
                  NULL,
                  (VOID **)&mFont
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if ((mGop->Mode == NULL) || (mGop->Mode->Info == NULL)) {
    return EFI_UNSUPPORTED;
  }

  mFrameBuffer = (UINT8 *)(UINTN)mGop->Mode->FrameBufferBase;
  mFrameWidth  = mGop->Mode->Info->HorizontalResolution;
  mFrameHeight = mGop->Mode->Info->VerticalResolution;
  mStride      = mGop->Mode->Info->PixelsPerScanLine * sizeof (UINT32);
  if ((mFrameBuffer == NULL) || (mFrameWidth == 0) || (mFrameHeight == 0)
      || (mGop->Mode->Info->PixelsPerScanLine < mFrameWidth))
  {
    return EFI_UNSUPPORTED;
  }

  Size = mGop->Mode->FrameBufferSize;
  if (Size == 0) {
    Size = mFrameWidth * mFrameHeight * sizeof (UINT32);
  }

  gDS->SetMemorySpaceAttributes (
         (EFI_PHYSICAL_ADDRESS)(UINTN)mFrameBuffer,
         Size,
         EFI_MEMORY_WB
         );

  mBackup = AllocatePool (Size);
  if (mBackup != NULL) {
    mBackupSize = Size;
    gBS->CopyMem (mBackup, mFrameBuffer, Size);
  }

  mFrameBufferSize = Size;

  /* RGB reserved 格式低位字节存放红色通道，调色板需要交换红蓝通道 */
  mSwapRedBlue = (BOOLEAN)(mGop->Mode->Info->PixelFormat == PixelRedGreenBlueReserved8BitPerColor);

  MirrorLoadGlyphs ();

  mAttribute     = (UINT8)EFI_TEXT_ATTR (EFI_LIGHTGRAY, EFI_BLACK);
  mCursorVisible = TRUE;
  return EFI_SUCCESS;
}

VOID
SerialShellMirrorShutdown (
  VOID
  )
{
  if ((mBackup != NULL) && (mFrameBuffer != NULL)) {
    gBS->CopyMem (mFrameBuffer, mBackup, mBackupSize);
    WriteBackDataCacheRange (mFrameBuffer, mBackupSize);
  }

  if (mBackup != NULL) {
    FreePool (mBackup);
  }

  if (mGrid != NULL) {
    FreePool (mGrid);
  }

  mBackup          = NULL;
  mBackupSize      = 0;
  mFrameBufferSize = 0;
  mGrid            = NULL;
  mColumns         = 0;
  mRows            = 0;
  mFrameBuffer     = NULL;
  mGop             = NULL;
  mFont            = NULL;
}

EFI_STATUS
SerialShellMirrorStart (
  IN UINTN  Columns,
  IN UINTN  Rows
  )
{
  UINTN  Scale;
  UINTN  Size;

  if ((mFrameBuffer == NULL) || (Columns == 0) || (Rows == 0)) {
    return EFI_NOT_FOUND;
  }

  Columns = MIN (Columns, (UINTN)MIRROR_MAX_COLUMNS);
  Rows    = MIN (Rows, (UINTN)MIRROR_MAX_ROWS);

  Scale = MIRROR_SCALE;
  while ((Scale > 1)
         && ((Columns * MIRROR_GLYPH_WIDTH * Scale > mFrameWidth)
             || (Rows * MIRROR_GLYPH_HEIGHT * Scale > mFrameHeight)))
  {
    Scale--;
  }

  Size = Columns * Rows * sizeof (MIRROR_CELL);
  if ((mGrid == NULL) || (Columns != mColumns) || (Rows != mRows)) {
    if (mGrid != NULL) {
      FreePool (mGrid);
    }

    mGrid = AllocateZeroPool (Size);
    if (mGrid == NULL) {
      return EFI_OUT_OF_RESOURCES;
    }
  }

  mColumns    = Columns;
  mRows       = Rows;
  mScale      = Scale;
  mCellWidth  = MIRROR_GLYPH_WIDTH * Scale;
  mCellHeight = MIRROR_GLYPH_HEIGHT * Scale;
  mOriginX    = (mFrameWidth - mColumns * mCellWidth) / 2;
  mOriginY    = (mFrameHeight - mRows * mCellHeight) / 2;
  mCursorVisible = TRUE;

  SerialShellMirrorClear ();
  return EFI_SUCCESS;
}

BOOLEAN
SerialShellMirrorGeometry (
  OUT UINTN  *Columns,
  OUT UINTN  *Rows
  )
{
  if (mGrid == NULL) {
    return FALSE;
  }

  *Columns = mColumns;
  *Rows    = mRows;
  return TRUE;
}

VOID
SerialShellMirrorOutput (
  IN CONST CHAR16  *String
  )
{
  if (mGrid == NULL) {
    return;
  }

  MirrorEraseCursor ();
  for ( ; *String != CHAR_NULL; String++) {
    switch (*String) {
      case CHAR_CARRIAGE_RETURN:
        mCursorX = 0;
        break;

      case CHAR_LINEFEED:
        MirrorNewLine ();
        break;

      case CHAR_BACKSPACE:
        if (mCursorX > 0) {
          mCursorX--;
        }

        break;

      case CHAR_TAB:
        do {
          MirrorPutChar (L' ');
        } while (((mCursorX % 8) != 0) && (mCursorX != 0));

        break;

      default:
        if (*String >= MIRROR_FIRST_CHAR) {
          MirrorPutChar (*String);
        }

        break;
    }
  }

  MirrorDrawCursor ();
  MirrorFlushDirty ();
}

VOID
SerialShellMirrorSetAttribute (
  IN UINTN  Attribute
  )
{
  MirrorEraseCursor ();
  mAttribute = (UINT8)Attribute;
  MirrorDrawCursor ();
  MirrorFlushDirty ();
}

VOID
SerialShellMirrorClear (
  VOID
  )
{
  if (mGrid == NULL) {
    return;
  }

  MirrorFill (0, 0, mFrameWidth, mFrameHeight, MirrorBackground ());
  ZeroMem (mGrid, mColumns * mRows * sizeof (MIRROR_CELL));
  mCursorX     = 0;
  mCursorY     = 0;
  mCursorDrawn = FALSE;
  MirrorDrawCursor ();
  MirrorFlushDirty ();
}

VOID
SerialShellMirrorSetCursor (
  IN UINTN  Column,
  IN UINTN  Row
  )
{
  if ((mGrid == NULL) || (Column >= mColumns) || (Row >= mRows)) {
    return;
  }

  MirrorEraseCursor ();
  mCursorX = Column;
  mCursorY = Row;
  MirrorDrawCursor ();
  MirrorFlushDirty ();
}

VOID
SerialShellMirrorEnableCursor (
  IN BOOLEAN  Visible
  )
{
  MirrorEraseCursor ();
  mCursorVisible = Visible;
  MirrorDrawCursor ();
  MirrorFlushDirty ();
}
