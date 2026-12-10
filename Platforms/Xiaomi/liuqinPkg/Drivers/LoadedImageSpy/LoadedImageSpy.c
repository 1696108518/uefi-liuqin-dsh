/** @file
  Halt the firmware at the first driver loaded after the console group and print the
  loaded-image list, so a photo names the module whose Start() is about to run.

  WHY: on this unit the DXE phase dies with a synchronous external abort after
  GraphicsConsole comes up, and the UEFI console has no scrollback, so the exception
  dump always covers the "Loading driver at ..." evidence. A 50 ms timer never fires in
  the dispatch window (the dispatcher runs at TPL_APPLICATION), so this driver uses the
  protocol-install notification instead: LoadedImageProtocol is installed for a driver
  before its entry point runs, so halting on the first install after the console group
  freezes the machine exactly one driver before the crash.

  Touches only gEfiLoadedImageProtocolGuid. No BlockIo, no writes, no timers.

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

typedef struct {
  EFI_PHYSICAL_ADDRESS  Base;
  UINT64                Size;
  CHAR8                 Name[64];
} SPY_RECORD;

STATIC SPY_RECORD  *mRecords;
STATIC UINTN        mCount;
STATIC UINTN        mConsoleAt;   // index of GraphicsConsole in the list, MAX_RECORDS if unseen
STATIC BOOLEAN      mHalted;
STATIC EFI_EVENT    mInstallEvent;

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
    if ((mConsoleAt == MAX_RECORDS) && (AsciiStrStr (mRecords[mCount].Name, "GraphicsConsole") != NULL)) {
      mConsoleAt = mCount;
    }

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

  Print (L"\r\nSPY: halt, %d images, console at %d\r\n", (UINT32)mCount, (UINT32)mConsoleAt);
  for (i = 0; i < mCount; ++i) {
    Print (L"%03d %012lx %06lx %a\r\n", (UINT32)i, mRecords[i].Base, mRecords[i].Size, mRecords[i].Name);
  }

  Print (L"SPY: end\r\n");
}

STATIC
VOID
EFIAPI
OnInstall (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mHalted) {
    return;
  }

  Capture ();

  // Console group is up and at least one more image has appeared since: that image's
  // entry point has not run yet, so this is the module that would crash next.
  if ((mConsoleAt != MAX_RECORDS) && (mCount > mConsoleAt + 1)) {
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
  VOID        *Registration;

  mRecords    = AllocateZeroPool (sizeof (SPY_RECORD) * MAX_RECORDS);
  mConsoleAt  = MAX_RECORDS;
  mHalted     = FALSE;
  Registration = NULL;
  if (mRecords == NULL) {
    return EFI_SUCCESS;
  }

  Status = gBS->CreateEvent (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, OnInstall, NULL, &mInstallEvent);
  if (EFI_ERROR (Status)) {
    return EFI_SUCCESS;
  }

  Status = gBS->RegisterProtocolNotify (&gEfiLoadedImageProtocolGuid, mInstallEvent, &Registration);
  if (EFI_ERROR (Status)) {
    return EFI_SUCCESS;
  }

  DEBUG ((DEBUG_ERROR, "SPY: armed (notify)\n"));
  return EFI_SUCCESS;
}
