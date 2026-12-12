/** @file
  串口调试 Shell 的屏幕镜像。

  屏幕侧不参与 Shell 的输入输出，只在 Shell 把字符交给 ACM 终端之后，把同一份
  文本再画到 GOP 帧缓冲上。字号取 8x19 字模的两倍：80 列占 1280 像素，64 行占
  2432 像素，在 1600x2560 的面板上留出对称的边距。

  屏幕镜像维护自己的字符格与光标：Shell 与 TerminalDxe 的游标在第 64 行停住，
  主机终端靠滚动继续输出，镜像因此也按终端语义滚动。进入之前保存整块帧缓冲，
  Shell 退出之后原样写回，SimpleInit 的界面因此不必重画。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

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

/* HII 默认字模的尺寸；与 MdePkg 的 EFI_GLYPH_WIDTH/EFI_GLYPH_HEIGHT 一致 */
#define MIRROR_GLYPH_WIDTH   8
#define MIRROR_GLYPH_HEIGHT  19
// 字模放大倍数：两倍字模在 1600x2560 的面板上落到 80x64 的格子
#define MIRROR_SCALE         2
// 字符格的上限，防止终端模式被改大之后越界
#define MIRROR_MAX_COLUMNS   200
#define MIRROR_MAX_ROWS      100
// 可缓存的 ASCII 范围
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
// 累计一次输出操作改动的矩形，操作结束时只回写这一块缓存
STATIC BOOLEAN                       mDirty;
STATIC UINTN                         mDirtyX0;
STATIC UINTN                         mDirtyY0;
STATIC UINTN                         mDirtyX1;
STATIC UINTN                         mDirtyY1;
// GOP 的像素格式是 RGB 时，32 位写入需要交换红蓝通道
STATIC BOOLEAN                       mSwapRedBlue;
// 每个 ASCII 字符一列 19 字节的点阵，位 7 是最左一列
STATIC UINT8  mGlyphs[MIRROR_LAST_CHAR - MIRROR_FIRST_CHAR + 1][MIRROR_GLYPH_HEIGHT];

/*
  CGA 的十六种颜色，按 EFI 文本属性的顺序排列。帧缓冲是 BlueGreenRedReserved，
  32 位小端写入时 0x00RRGGBB 正好落到 B、G、R、0 四个字节。
*/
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

/*
  把累计的脏矩形回写到内存。SimpleFbDxe 的帧缓冲是可缓存的，显示控制器读到的
  是内存；不主动回写时，屏幕要等缓存换出才更新，滚动一行会拖到一秒。
*/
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

  // 缓存维护按行进行，起止地址对齐到 64 字节；越界的尾部不再回写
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
    // 镜像只有 ASCII 字模；其余字符画成问号，至少让现场知道这里还有一个字符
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

  // 目的行始终在来源行之前，逐行向上搬运不会覆盖还没读到的来源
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

/**
  找 GOP 与 HII 字体，保存帧缓冲内容并缓存 ASCII 字模。

  @retval EFI_SUCCESS       镜像可用
  @retval 其它              GOP 或字体缺失，调用方退回只有串口的路径
**/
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

  // 整块帧缓冲留一份，Shell 退出后原样写回，SimpleInit 的界面因此不必重画
  Size = mGop->Mode->FrameBufferSize;
  if (Size == 0) {
    Size = mFrameWidth * mFrameHeight * sizeof (UINT32);
  }

  //
  // 帧缓冲按不可缓存映射时，滚动整屏要在几十 MB/s 的路径上搬运十几 MB，一行
  // 就会拖到几百毫秒。改成写回缓存后拷贝在缓存里完成，显示内容由
  // MirrorFlushDirty 统一回写，显示控制器读到的仍是最新画面。
  //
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

  mSwapRedBlue = (BOOLEAN)(mGop->Mode->Info->PixelFormat == PixelRedGreenBlueReserved8BitPerColor);

  MirrorLoadGlyphs ();

  mAttribute     = (UINT8)EFI_TEXT_ATTR (EFI_LIGHTGRAY, EFI_BLACK);
  mCursorVisible = TRUE;
  return EFI_SUCCESS;
}

/**
  释放镜像占用的资源，并把进入之前保存的帧缓冲写回去。
**/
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

/**
  按给定列数与行数布置字符格，清屏并把光标放到左上角。

  @param[in] Columns  列数
  @param[in] Rows     行数

  @retval EFI_SUCCESS      镜像已布置
  @retval EFI_NOT_FOUND    GOP 或帧缓冲不可用
**/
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

/**
  当前镜像的列数与行数。

  @param[out] Columns  列数
  @param[out] Rows     行数

  @retval TRUE   镜像已布置
  @retval FALSE  镜像未初始化
**/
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

/**
  把一段文本画到屏幕上。

  @param[in] String  以 0 结尾的文本
**/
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

/**
  设置后续文本的前景与背景色。

  @param[in] Attribute  EFI 文本属性
**/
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

/**
  清屏并把光标移到左上角。
**/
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

/**
  移动光标；越界时忽略。

  @param[in] Column  列
  @param[in] Row     行
**/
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

/**
  显示或隐藏光标。

  @param[in] Visible  是否显示
**/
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
