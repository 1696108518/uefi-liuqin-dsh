/** @file
  Print the firmware's loaded-image list, then halt, so a photo shows the load order.

  WHY: on this unit the DXE phase dies with a synchronous external abort and the UEFI
  console has no scrollback, so the "Loading driver at ..." lines that would name the
  faulting module are pushed off screen by the exception dump. This driver keeps the
  list on screen instead: it samples LoadedImageProtocol, waits until GraphicsConsole
  has been loaded (the console is up, so every later driver is post-console), adds a
  short delay, prints the whole list oldest-first and calls CpuDeadLoop().

  It deliberately touches NOTHING else: no BlockIo, no writes, no protocol beyond
  gEfiLoadedImageProtocolGuid. An earlier revision enumerated BlockIo handles and
  faulted itself with a fixed data abort, which masked the real one.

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
#include <Protocol/LoadedImage.h>
#include <Protocol/DevicePath.h>

#define MAX_RECORDS  192
#define HOLD_TICKS   2

typedef struct {
  EFI_PHYSICAL_ADDRESS  Base;
  UINT64                Size;
  CHAR8                 Name[64];
} SPY_RECORD;

STATIC SPY_RECORD  *mRecords;
STATIC UINTN        mCount;
STATIC EFI_EVENT    mTimer;
STATIC BOOLEAN      mConsoleSeen;
STATIC BOOLEAN      mHalted;
STATIC UINTN        mTick;
STATIC UINTN        mConsoleTick;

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
VOID
DumpList (
  VOID
  )
{
  UINTN  i;

  Print (L"\r\nSPY: halt at tick %d, %d images, console tick %d\r\n",
         (UINT32)mTick, (UINT32)mCount, (UINT32)mConsoleTick);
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

  if (!mConsoleSeen) {
    for (i = 0; i < mCount; ++i) {
      if (AsciiStrStr (mRecords[i].Name, "GraphicsConsole") != NULL) {
        mConsoleSeen = TRUE;
        mConsoleTick = mTick;
        break;
      }
    }
  }

  if (mConsoleSeen && !mHalted && (mTick >= mConsoleTick + HOLD_TICKS)) {
    mHalted = TRUE;
    DumpList ();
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
  EFI_STATUS  Status;

  mRecords = AllocateZeroPool (sizeof (SPY_RECORD) * MAX_RECORDS);
  if (mRecords == NULL) {
    return EFI_SUCCESS;
  }

  Status = gBS->CreateEvent (EVT_TIMER, TPL_CALLBACK, OnTimer, NULL, &mTimer);
  if (EFI_ERROR (Status)) {
    return EFI_SUCCESS;
  }

  gBS->SetTimer (mTimer, TimerPeriodic, 50 * 1000 * 10);

  DEBUG ((DEBUG_ERROR, "SPY: armed\n"));
  return EFI_SUCCESS;
}
