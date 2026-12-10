/** @file
  Record the firmware's loaded-image list into a scratch partition, and if that is not
  possible, print the BlockIo inventory and halt so a photo shows why.

  WHY: on this unit the DXE phase dies with a synchronous external abort and the UEFI
  console has no scrollback, so the "Loading driver at ..." lines are pushed off screen by
  the exception dump. This driver keeps the load order in a partition instead:

      adb shell su -c 'dd if=/dev/block/by-name/xbl_sc_logs bs=4096 count=8 | strings'

  Every 100 ms it notes newly loaded images (base / size / FV path) and rewrites the same
  32 KiB. The target must be a writable logical partition (never a whole LUN), matched by
  size: 572887040 = xbl_sc_logs, then 33554432 / 67108864 / 314572800. A target whose
  WriteBlocks fails is blacklisted so the next candidate is tried.

  If nothing could be written by 1.5 s, it prints the BlockIo inventory (size, block size,
  read-only) and halts, which is the diagnostic for the case no size matched.

  Diagnostic only: remove the INF from Include/APRIORI.inc, Include/DXE.inc and
  liuqin.dsc once the fault is located.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#include <Uefi.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiLib.h>
#include <Library/DevicePathLib.h>
#include <Library/DebugLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/DevicePath.h>

#define MAX_RECORDS  192
#define REC_BYTES    160
#define LOG_BYTES    (MAX_RECORDS * REC_BYTES)
#define MAX_TRIED    8
#define GIVE_UP_TICK 15

typedef struct {
  EFI_PHYSICAL_ADDRESS  Base;
  UINT64                Size;
  CHAR8                 Name[64];
} SPY_RECORD;

STATIC SPY_RECORD             *mRecords;
STATIC UINTN                   mCount;
STATIC UINTN                   mWritten;
STATIC UINT8                  *mBuffer;
STATIC EFI_EVENT               mTimer;
STATIC EFI_BLOCK_IO_PROTOCOL  *mBlock;
STATIC UINT64                  mTried[MAX_TRIED];
STATIC UINTN                   mTriedCount;
STATIC BOOLEAN                 mEverWrote;
STATIC UINTN                   mTick;
STATIC BOOLEAN                 mReported;
STATIC BOOLEAN                 mConsoleSeen;
STATIC UINTN                   mConsoleTick;

STATIC
BOOLEAN
WasTried (
  IN UINT64  Bytes
  )
{
  UINTN  i;

  for (i = 0; i < mTriedCount; ++i) {
    if (mTried[i] == Bytes) {
      return TRUE;
    }
  }

  return FALSE;
}

STATIC
UINT64
MediaBytes (
  IN EFI_BLOCK_IO_MEDIA  *Media
  )
{
  if ((Media == NULL) || (Media->LastBlock == 0xFFFFFFFFFFFFFFFFULL)) {
    return 0;
  }

  return (Media->LastBlock + 1) * Media->BlockSize;
}

STATIC
VOID
NameFromPath (
  IN  EFI_DEVICE_PATH_PROTOCOL  *Dp,
  OUT CHAR8                     *Out,
  IN  UINTN                      OutLen
  )
{
  UINTN  i;

  Out[0] = 0;
  while ((Dp != NULL) && !IsDevicePathEnd (Dp)) {
    if ((DevicePathType (Dp) == MEDIA_DEVICE_PATH) &&
        (DevicePathSubType (Dp) == MEDIA_FILEPATH_DP))
    {
      CHAR16  *Str;

      Str = ((FILEPATH_DEVICE_PATH *)Dp)->PathName;
      for (i = 0; (Str[i] != 0) && (i + 1 < OutLen); ++i) {
        Out[i] = (CHAR8)(Str[i] & 0xFF);
      }

      Out[i] = 0;
      return;
    }

    Dp = NextDevicePathNode (Dp);
  }
}

STATIC
VOID
Capture (
  VOID
  )
{
  EFI_HANDLE  *Handles;
  UINTN        Count;
  UINTN        i;
  UINTN        j;

  Handles = NULL;
  Count   = 0;
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiLoadedImageProtocolGuid, NULL, &Count, &Handles))) {
    return;
  }

  for (i = 0; i < Count; ++i) {
    EFI_LOADED_IMAGE_PROTOCOL  *Image;
    BOOLEAN                     Known;

    Image = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (Handles[i], &gEfiLoadedImageProtocolGuid, (VOID **)&Image))) {
      continue;
    }

    if ((Image == NULL) || (Image->ImageBase == NULL) || (mCount >= MAX_RECORDS)) {
      continue;
    }

    Known = FALSE;
    for (j = 0; j < mCount; ++j) {
      if (mRecords[j].Base == (EFI_PHYSICAL_ADDRESS)(UINTN)Image->ImageBase) {
        Known = TRUE;
        break;
      }
    }

    if (Known) {
      continue;
    }

    mRecords[mCount].Base = (EFI_PHYSICAL_ADDRESS)(UINTN)Image->ImageBase;
    mRecords[mCount].Size = Image->ImageSize;
    NameFromPath (Image->FilePath, mRecords[mCount].Name, sizeof (mRecords[mCount].Name));
    ++mCount;
  }

  FreePool (Handles);
}

STATIC
EFI_BLOCK_IO_PROTOCOL *
FindScratch (
  VOID
  )
{
  STATIC CONST UINT64  Prefer[] = { 572887040ULL, 33554432ULL, 67108864ULL, 314572800ULL };
  EFI_HANDLE          *Handles;
  UINTN                Count;
  UINTN                i;
  UINTN                p;

  Handles = NULL;
  Count   = 0;
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles))) {
    return NULL;
  }

  for (p = 0; p < sizeof (Prefer) / sizeof (Prefer[0]); ++p) {
    if (WasTried (Prefer[p])) {
      continue;
    }

    for (i = 0; i < Count; ++i) {
      EFI_BLOCK_IO_PROTOCOL  *Blk;

      Blk = NULL;
      if (EFI_ERROR (gBS->HandleProtocol (Handles[i], &gEfiBlockIoProtocolGuid, (VOID **)&Blk))) {
        continue;
      }

      if ((Blk == NULL) || (Blk->Media == NULL) || !Blk->Media->MediaPresent ||
          !Blk->Media->LogicalPartition || Blk->Media->ReadOnly)
      {
        continue;
      }

      if (MediaBytes (Blk->Media) != Prefer[p]) {
        continue;
      }

      FreePool (Handles);
      return Blk;
    }
  }

  FreePool (Handles);
  return NULL;
}

STATIC
VOID
Flush (
  VOID
  )
{
  UINTN        i;
  UINTN        Off;
  UINTN        Bytes;
  EFI_STATUS   Status;

  if (mCount == mWritten) {
    return;
  }

  if (mBlock == NULL) {
    mBlock = FindScratch ();
    if (mBlock == NULL) {
      return;
    }
  }

  ZeroMem (mBuffer, LOG_BYTES);
  Off = 0;
  for (i = 0; i < mCount; ++i) {
    AsciiSPrint (
      (CHAR8 *)mBuffer + Off,
      REC_BYTES,
      "%03u base=%010lx size=%06lx %a\n",
      (UINT32)i,
      mRecords[i].Base,
      mRecords[i].Size,
      mRecords[i].Name
      );
    Off += REC_BYTES;
  }

  Bytes = LOG_BYTES - (LOG_BYTES % mBlock->Media->BlockSize);
  Status = mBlock->WriteBlocks (mBlock, mBlock->Media->MediaId, 0, Bytes, mBuffer);
  if (EFI_ERROR (Status)) {
    if (mTriedCount < MAX_TRIED) {
      mTried[mTriedCount++] = MediaBytes (mBlock->Media);
    }

    mBlock = NULL;
    return;
  }

  mEverWrote = TRUE;
  mWritten   = mCount;
}

STATIC
VOID
Report (
  VOID
  )
{
  EFI_HANDLE  *Handles;
  UINTN        Count;
  UINTN        i;
  UINTN        shown;

  Handles = NULL;
  Count   = 0;
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles))) {
    Print (L"SPY: no BlockIo handles at all\r\n");
    return;
  }

  Print (L"SPY: wrote=%d records=%d handles=%d\r\n", mEverWrote, (UINT32)mCount, (UINT32)Count);
  Print (L"SPY: size bs ro lp : ");
  shown = 0;
  for (i = 0; (i < Count) && (shown < 12); ++i) {
    EFI_BLOCK_IO_PROTOCOL  *Blk;
    UINT64                  Bytes;

    Blk = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (Handles[i], &gEfiBlockIoProtocolGuid, (VOID **)&Blk))) {
      continue;
    }

    if ((Blk == NULL) || (Blk->Media == NULL)) {
      continue;
    }

    Bytes = MediaBytes (Blk->Media);
    if (Bytes == 0) {
      continue;
    }

    Print (L"%lx/%x/%d/%d ", Bytes, Blk->Media->BlockSize,
           Blk->Media->ReadOnly, Blk->Media->LogicalPartition);
    ++shown;
  }

  Print (L"\r\n");
  FreePool (Handles);
}

STATIC
VOID
DumpList (
  VOID
  )
{
  UINTN  i;

  Print (L"\r\nSPY: halt, %d images, console tick %d, wrote=%d\r\n", (UINT32)mCount, (UINT32)mConsoleTick, mEverWrote);
  for (i = 0; i < mCount; ++i) {
    Print (L"%03d %012lx %06lx %a\r\n", (UINT32)i, mRecords[i].Base, mRecords[i].Size, mRecords[i].Name);
  }

  Print (L"SPY: end\r\n");
}

STATIC
VOID
EFIAPI
OnTimer (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  UINTN  i;

  ++mTick;
  Capture ();
  Flush ();

  if (!mConsoleSeen) {
    for (i = 0; i < mCount; ++i) {
      if (AsciiStrStr (mRecords[i].Name, "GraphicsConsole") != NULL) {
        mConsoleSeen = TRUE;
        mConsoleTick = mTick;
        break;
      }
    }
  }

  if (mConsoleSeen && !mReported && (mTick >= mConsoleTick + 5)) {
    mReported = TRUE;
    DumpList ();
    CpuDeadLoop ();
  }

  if (!mReported && !mEverWrote && !mConsoleSeen && (mTick >= GIVE_UP_TICK + 200)) {
    mReported = TRUE;
    Report ();
    CpuDeadLoop ();
  }
}

EFI_STATUS
EFIAPI
LoadedImageSpyEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS           Status;
  EFI_PHYSICAL_ADDRESS Buffer;

  Buffer = 0;
  Status = gBS->AllocatePages (AllocateAnyPages, EfiBootServicesData, EFI_SIZE_TO_PAGES (LOG_BYTES), &Buffer);
  if (EFI_ERROR (Status)) {
    return EFI_SUCCESS;
  }

  mBuffer  = (UINT8 *)(UINTN)Buffer;
  mRecords = AllocateZeroPool (sizeof (SPY_RECORD) * MAX_RECORDS);
  if (mRecords == NULL) {
    return EFI_SUCCESS;
  }

  ZeroMem (mBuffer, LOG_BYTES);
  mCount      = 0;
  mWritten    = 0;
  mEverWrote  = FALSE;
  mTick       = 0;
  mReported   = FALSE;
  mConsoleSeen = FALSE;
  mConsoleTick = 0;
  mTriedCount = 0;

  Status = gBS->CreateEvent (EVT_TIMER, TPL_CALLBACK, OnTimer, NULL, &mTimer);
  if (EFI_ERROR (Status)) {
    return EFI_SUCCESS;
  }

  gBS->SetTimer (mTimer, TimerPeriodic, 100 * 1000 * 10);

  DEBUG ((DEBUG_ERROR, "SPY: armed\n"));
  return EFI_SUCCESS;
}
