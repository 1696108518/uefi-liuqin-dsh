/** @file
  Record the firmware's loaded-image list into a scratch partition.

  WHY: on this unit the DXE phase dies with a synchronous external abort, and the
  UEFI console has no scrollback, so the "Loading driver at ..." lines that would
  name the faulting module are pushed off screen by the exception dump. This driver
  keeps that list in a partition instead of on the console: every 100 ms it notes
  newly loaded images (base / size / entry point / FV path) and rewrites the same
  sectors, so after the crash the last written block holds the load order up to the
  fault. Read it back from Android with:

      adb shell su -c 'dd if=/dev/block/by-name/xbl_sc_logs bs=4096 count=8 | strings'

  The target is a logical partition (never a whole LUN), writable, matched by size:
  572887040 = xbl_sc_logs, then 33554432 / 67108864 / 314572800 as fallbacks.
  32 KiB at LBA 0 is all it touches. Diagnostic only: remove the INF from
  Include/APRIORI.inc and liuqin.dsc once the fault is located.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#include <Uefi.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/DevicePathLib.h>
#include <Library/DebugLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/DevicePath.h>

#define MAX_RECORDS  192
#define REC_BYTES    160
#define LOG_BYTES    (MAX_RECORDS * REC_BYTES)

typedef struct {
  EFI_PHYSICAL_ADDRESS  Base;
  UINT64                Size;
  EFI_PHYSICAL_ADDRESS  Entry;
  CHAR8                 Name[64];
} SPY_RECORD;

STATIC SPY_RECORD             *mRecords;
STATIC UINTN                   mCount;
STATIC UINTN                   mWritten;
STATIC UINT8                  *mBuffer;
STATIC EFI_EVENT               mTimer;
STATIC EFI_BLOCK_IO_PROTOCOL  *mBlock;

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

    mRecords[mCount].Base  = (EFI_PHYSICAL_ADDRESS)(UINTN)Image->ImageBase;
    mRecords[mCount].Size  = Image->ImageSize;
    mRecords[mCount].Entry = (EFI_PHYSICAL_ADDRESS)(UINTN)Image->EntryPoint;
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
    for (i = 0; i < Count; ++i) {
      EFI_BLOCK_IO_PROTOCOL  *Blk;

      Blk = NULL;
      if (EFI_ERROR (gBS->HandleProtocol (Handles[i], &gEfiBlockIoProtocolGuid, (VOID **)&Blk))) {
        continue;
      }

      if ((Blk == NULL) || (Blk->Media == NULL) || !Blk->Media->MediaPresent ||
          !Blk->Media->LogicalPartition || Blk->Media->ReadOnly ||
          (Blk->Media->LastBlock == 0xFFFFFFFFFFFFFFFFULL))
      {
        continue;
      }

      if ((Blk->Media->LastBlock + 1) * Blk->Media->BlockSize != Prefer[p]) {
        continue;
      }

      FreePool (Handles);
      DEBUG ((DEBUG_ERROR, "SPY: target %lu bytes, block size %u\n",
              (UINT64)(Blk->Media->LastBlock + 1) * Blk->Media->BlockSize, Blk->Media->BlockSize));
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
      "%03u base=%010lx size=%06lx entry=%010lx %a\n",
      (UINT32)i,
      mRecords[i].Base,
      mRecords[i].Size,
      mRecords[i].Entry,
      mRecords[i].Name
      );
    Off += REC_BYTES;
  }

  Bytes = LOG_BYTES - (LOG_BYTES % mBlock->Media->BlockSize);
  Status = mBlock->WriteBlocks (mBlock, mBlock->Media->MediaId, 0, Bytes, mBuffer);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "SPY: write %r\n", Status));
    mBlock = NULL;
    return;
  }

  mWritten = mCount;
}

STATIC
VOID
EFIAPI
OnTimer (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  Capture ();
  Flush ();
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
  mCount   = 0;
  mWritten = 0;

  Status = gBS->CreateEvent (EVT_TIMER, TPL_CALLBACK, OnTimer, NULL, &mTimer);
  if (EFI_ERROR (Status)) {
    return EFI_SUCCESS;
  }

  gBS->SetTimer (mTimer, TimerPeriodic, 100 * 1000 * 10);

  DEBUG ((DEBUG_ERROR, "SPY: armed\n"));
  return EFI_SUCCESS;
}
