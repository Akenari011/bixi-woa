/** @file
  bixi-woa Zero-Flash In-RAM UEFI Runtime Variable Emulator (BixiRtVarDxe.efi).

  On BL-locked Xiaomi MIX Flip 2 (bixi / SM8750-AB) booting via stock PABL-FB:
    1. Stock Qualcomm VariableDxe stores variables in UFS LUN4 uefivarstore and
       disables runtime GetVariable/SetVariable after ExitBootServices() (returning
       EFI_UNSUPPORTED and clearing variable bits in EFI_RT_PROPERTIES_TABLE).
    2. Launching bootmgfw.efi via LoadImage/StartImage bypasses BDS Boot####, so
       BootCurrent / BootOrder / Boot0000 are absent when Windows Setup runs
       Callback_UpdateBootCode / ModifyBootEntriesUEFI.

  This 4 KiB page-aligned DXE_RUNTIME_DRIVER provides a 100% self-contained
  256 KiB EfiRuntimeServicesData variable store across ExitBootServices() and
  SetVirtualAddressMap(), with zero writes to physical UFS flash.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Guid/EventGroup.h>
#include <Guid/GlobalVariable.h>
#include <Guid/RtPropertiesTable.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/DevicePath.h>

#include "../../Include/Protocol/BixiRtVarControl.h"

#define BIXI_RTVAR_STORE_PAGES      64U                  // 256 KiB total runtime store
#define BIXI_RTVAR_STORE_BYTES      (BIXI_RTVAR_STORE_PAGES * 4096U)
#define BIXI_RTVAR_SNAP_BUDGET      (192U * 1024U)       // Reserve >=64 KiB for OS SetVariable
#define BIXI_RTVAR_MAX_SINGLE_SNAP  (32U * 1024U)
#define BIXI_RTVAR_MAGIC            0x53565452U          // 'RTVS'

#define BIXI_RT_VAR_MASK ( \
  EFI_RT_SUPPORTED_GET_VARIABLE | \
  EFI_RT_SUPPORTED_GET_NEXT_VARIABLE_NAME | \
  EFI_RT_SUPPORTED_SET_VARIABLE | \
  EFI_RT_SUPPORTED_QUERY_VARIABLE_INFO )

typedef struct {
  UINT32  Magic;
  UINT32  UsedBytes;
  UINT32  Capacity;
  UINT32  EntryCount;
  UINT8   Pool[1];
} BIXI_RTVAR_STORE;

typedef struct {
  EFI_GUID  VendorGuid;
  UINT32    Attributes;
  UINT32    NameBytes;   // Includes terminating NUL CHAR16
  UINT32    DataBytes;
  UINT32    TotalBytes;  // 8-byte aligned sizeof(BIXI_RTVAR_REC) + NameBytes + DataBytes
} BIXI_RTVAR_REC;

STATIC EFI_GUID  mBixiRtVarControlGuid = BIXI_RTVAR_CONTROL_PROTOCOL_GUID;
STATIC EFI_GUID  mRtPropGuid           = EFI_RT_PROPERTIES_TABLE_GUID;
STATIC EFI_GUID  mGlobalVarGuid        = EFI_GLOBAL_VARIABLE;

STATIC BIXI_RTVAR_STORE          *mStore                 = NULL;
STATIC EFI_RUNTIME_SERVICES      *mSavedRT               = NULL;
STATIC EFI_CONVERT_POINTER       mConvertPointer         = NULL;
STATIC BOOLEAN                   mActivated              = FALSE;
STATIC BOOLEAN                   mAtRuntime              = FALSE;

// Boot-time saved pointers for clean Deactivate() if bootmgfw.efi returns
STATIC EFI_GET_VARIABLE             mOrigGetVariable         = NULL;
STATIC EFI_GET_NEXT_VARIABLE_NAME   mOrigGetNextVariableName = NULL;
STATIC EFI_SET_VARIABLE             mOrigSetVariable         = NULL;
STATIC EFI_QUERY_VARIABLE_INFO      mOrigQueryVariableInfo   = NULL;
STATIC EFI_RT_PROPERTIES_TABLE      *mOrigRtPropTable        = NULL;
STATIC BOOLEAN                      mHadOrigRtPropTable      = FALSE;
STATIC EFI_RT_PROPERTIES_TABLE      *mRtPropOverride         = NULL;
STATIC EFI_EVENT                    mExitBsEvent             = NULL;
STATIC EFI_EVENT                    mVirtMapEvent            = NULL;
STATIC EFI_HANDLE                   mCtrlHandle              = NULL;

// ---------------------------------------------------------------------------
// Self-contained Runtime-safe pure-C helpers (zero external calls at runtime)
// ---------------------------------------------------------------------------

STATIC
UINT32
RtAlign8 (
  IN UINT32  Val
  )
{
  return (Val + 7U) & ~7U;
}

STATIC
VOID
RtMemZero (
  OUT VOID   *Dst,
  IN  UINTN  Len
  )
{
  volatile UINT8  *P = (volatile UINT8 *)Dst;
  while (Len-- > 0) {
    *P++ = 0;
  }
}

STATIC
VOID
RtMemCopy (
  OUT VOID        *Dst,
  IN  CONST VOID  *Src,
  IN  UINTN       Len
  )
{
  UINT8        *D = (UINT8 *)Dst;
  CONST UINT8  *S = (CONST UINT8 *)Src;
  while (Len-- > 0) {
    *D++ = *S++;
  }
}

STATIC
VOID
RtMemMove (
  OUT VOID        *Dst,
  IN  CONST VOID  *Src,
  IN  UINTN       Len
  )
{
  UINT8        *D = (UINT8 *)Dst;
  CONST UINT8  *S = (CONST UINT8 *)Src;

  if ((D == S) || (Len == 0)) {
    return;
  }
  if (D < S) {
    while (Len-- > 0) {
      *D++ = *S++;
    }
  } else {
    D += Len;
    S += Len;
    while (Len-- > 0) {
      *--D = *--S;
    }
  }
}

STATIC
BOOLEAN
RtGuidEq (
  IN CONST EFI_GUID  *A,
  IN CONST EFI_GUID  *B
  )
{
  CONST UINT8  *Pa = (CONST UINT8 *)A;
  CONST UINT8  *Pb = (CONST UINT8 *)B;
  UINT8        Diff = 0;
  UINTN        Idx;

  for (Idx = 0; Idx < sizeof (EFI_GUID); Idx++) {
    Diff |= (UINT8)(Pa[Idx] ^ Pb[Idx]);
  }
  return (BOOLEAN)(Diff == 0);
}

STATIC
BOOLEAN
RtStrEq (
  IN CONST CHAR16  *A,
  IN CONST CHAR16  *B
  )
{
  while ((*A != L'\0') && (*A == *B)) {
    A++;
    B++;
  }
  return (BOOLEAN)(*A == *B);
}

STATIC
UINT32
RtStrBytes (
  IN CONST CHAR16  *Str,
  IN UINT32        MaxChars
  )
{
  UINT32  Idx;
  for (Idx = 0; Idx < MaxChars; Idx++) {
    if (Str[Idx] == L'\0') {
      return (Idx + 1U) * sizeof (CHAR16);
    }
  }
  return 0;
}

STATIC
UINT32
RtCrc32 (
  IN CONST VOID  *Data,
  IN UINTN       Len
  )
{
  CONST UINT8  *P  = (CONST UINT8 *)Data;
  UINT32       Crc = 0xFFFFFFFFU;
  UINTN        Idx;
  UINTN        Bit;

  for (Idx = 0; Idx < Len; Idx++) {
    Crc ^= (UINT32)P[Idx];
    for (Bit = 0; Bit < 8; Bit++) {
      if ((Crc & 1U) != 0) {
        Crc = (Crc >> 1) ^ 0xEDB88320U;
      } else {
        Crc >>= 1;
      }
    }
  }
  return ~Crc;
}

STATIC
VOID
RtUpdateTableCrc (
  IN OUT EFI_TABLE_HEADER  *Hdr
  )
{
  if ((Hdr == NULL) || (Hdr->HeaderSize < sizeof (EFI_TABLE_HEADER)) || (Hdr->HeaderSize > 4096U)) {
    return;
  }
  Hdr->CRC32 = 0;
  Hdr->CRC32 = RtCrc32 (Hdr, Hdr->HeaderSize);
}

STATIC
BOOLEAN
RtIsVisible (
  IN CONST BIXI_RTVAR_REC  *Rec
  )
{
  if (mAtRuntime && ((Rec->Attributes & EFI_VARIABLE_RUNTIME_ACCESS) == 0)) {
    return FALSE;
  }
  return TRUE;
}

STATIC
BIXI_RTVAR_REC *
RtFindRecord (
  IN  CONST CHAR16    *VariableName,
  IN  CONST EFI_GUID  *VendorGuid,
  OUT UINT32          *OutOffset OPTIONAL
  )
{
  UINT32  Off = 0;

  if ((mStore == NULL) || (mStore->Magic != BIXI_RTVAR_MAGIC)) {
    return NULL;
  }

  while (Off + sizeof (BIXI_RTVAR_REC) <= mStore->UsedBytes) {
    BIXI_RTVAR_REC  *Rec = (BIXI_RTVAR_REC *)(VOID *)(mStore->Pool + Off);
    CONST CHAR16    *RecName;

    if ((Rec->TotalBytes < sizeof (BIXI_RTVAR_REC)) || (Off + Rec->TotalBytes > mStore->UsedBytes)) {
      break;
    }
    RecName = (CONST CHAR16 *)(CONST VOID *)(mStore->Pool + Off + sizeof (BIXI_RTVAR_REC));
    if (RtGuidEq (&Rec->VendorGuid, VendorGuid) && RtStrEq (RecName, VariableName)) {
      if (OutOffset != NULL) {
        *OutOffset = Off;
      }
      return Rec;
    }
    Off += Rec->TotalBytes;
  }

  return NULL;
}

STATIC
VOID
RtRemoveRecordAt (
  IN UINT32  Off,
  IN UINT32  RecTotal
  )
{
  UINT32  TailBytes;

  if ((mStore == NULL) || (Off + RecTotal > mStore->UsedBytes)) {
    return;
  }
  TailBytes = mStore->UsedBytes - (Off + RecTotal);
  if (TailBytes > 0) {
    RtMemMove (mStore->Pool + Off, mStore->Pool + Off + RecTotal, TailBytes);
  }
  mStore->UsedBytes -= RecTotal;
  if (mStore->EntryCount > 0) {
    mStore->EntryCount--;
  }
}

STATIC
EFI_STATUS
RtUpsertInternal (
  IN CONST CHAR16    *VariableName,
  IN CONST EFI_GUID  *VendorGuid,
  IN UINT32          Attributes,
  IN UINTN           DataSize,
  IN CONST VOID      *Data,
  IN BOOLEAN         EnforceRuntimeRules
  )
{
  UINT32          NameBytes;
  UINT32          CleanAttr;
  BOOLEAN         IsAppend;
  BOOLEAN         IsDelete;
  UINT32          ExistOff = 0;
  BIXI_RTVAR_REC  *ExistRec;
  UINT32          NewDataBytes;
  UINT32          NewTotal;
  BIXI_RTVAR_REC  *DstRec;
  UINT8           *DstName;
  UINT8           *DstData;

  if ((mStore == NULL) || (mStore->Magic != BIXI_RTVAR_MAGIC)) {
    return EFI_DEVICE_ERROR;
  }
  if ((VariableName == NULL) || (VariableName[0] == L'\0') || (VendorGuid == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  NameBytes = RtStrBytes (VariableName, 1024U);
  if (NameBytes == 0) {
    return EFI_INVALID_PARAMETER;
  }

  if ((Attributes & (EFI_VARIABLE_HARDWARE_ERROR_RECORD |
                     EFI_VARIABLE_AUTHENTICATED_WRITE_ACCESS |
                     EFI_VARIABLE_TIME_BASED_AUTHENTICATED_WRITE_ACCESS)) != 0)
  {
    return EFI_UNSUPPORTED;
  }

  IsAppend  = (BOOLEAN)((Attributes & EFI_VARIABLE_APPEND_WRITE) != 0);
  CleanAttr = Attributes & ~EFI_VARIABLE_APPEND_WRITE;
  IsDelete  = (BOOLEAN)((DataSize == 0) ||
                        ((CleanAttr & (EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS)) == 0));

  if (EnforceRuntimeRules && mAtRuntime) {
    if (((CleanAttr & EFI_VARIABLE_RUNTIME_ACCESS) != 0) &&
        ((CleanAttr & EFI_VARIABLE_BOOTSERVICE_ACCESS) == 0))
    {
      return EFI_INVALID_PARAMETER;
    }
  }

  ExistRec = RtFindRecord (VariableName, VendorGuid, &ExistOff);
  if ((ExistRec != NULL) && EnforceRuntimeRules && mAtRuntime &&
      ((ExistRec->Attributes & EFI_VARIABLE_RUNTIME_ACCESS) == 0))
  {
    return EFI_NOT_FOUND;
  }

  if (IsDelete) {
    if (IsAppend && (DataSize == 0)) {
      return (ExistRec != NULL) ? EFI_SUCCESS : EFI_NOT_FOUND;
    }
    if (ExistRec == NULL) {
      return EFI_NOT_FOUND;
    }
    RtRemoveRecordAt (ExistOff, ExistRec->TotalBytes);
    return EFI_SUCCESS;
  }

  if ((Data == NULL) || (DataSize > mStore->Capacity)) {
    return EFI_INVALID_PARAMETER;
  }

  if (EnforceRuntimeRules && ((CleanAttr & EFI_VARIABLE_BOOTSERVICE_ACCESS) == 0)) {
    return EFI_INVALID_PARAMETER;
  }
  if (EnforceRuntimeRules && mAtRuntime && ((CleanAttr & EFI_VARIABLE_RUNTIME_ACCESS) == 0)) {
    return EFI_INVALID_PARAMETER;
  }

  if ((ExistRec != NULL) && IsAppend) {
    UINT32  OldBytes = ExistRec->DataBytes;
    UINT32  OldTotal = ExistRec->TotalBytes;
    UINT32  OldNameB = ExistRec->NameBytes;

    if ((UINT64)OldBytes + (UINT64)DataSize > (UINT64)mStore->Capacity) {
      return EFI_OUT_OF_RESOURCES;
    }
    NewDataBytes = OldBytes + (UINT32)DataSize;
    NewTotal     = RtAlign8 ((UINT32)sizeof (BIXI_RTVAR_REC) + NameBytes + NewDataBytes);
    if ((mStore->UsedBytes - OldTotal + NewTotal) > mStore->Capacity) {
      return EFI_OUT_OF_RESOURCES;
    }

    // Append in place at end of pool if needed by temporarily staging old data when moving
    DstRec  = (BIXI_RTVAR_REC *)(VOID *)(mStore->Pool + mStore->UsedBytes);
    if ((mStore->UsedBytes + NewTotal) <= mStore->Capacity) {
      CONST UINT8  *OldData = mStore->Pool + ExistOff + sizeof (BIXI_RTVAR_REC) + OldNameB;
      DstRec->VendorGuid = *VendorGuid;
      DstRec->Attributes = ExistRec->Attributes;
      DstRec->NameBytes  = NameBytes;
      DstRec->DataBytes  = NewDataBytes;
      DstRec->TotalBytes = NewTotal;
      DstName            = (UINT8 *)DstRec + sizeof (BIXI_RTVAR_REC);
      DstData            = DstName + NameBytes;
      RtMemZero (DstRec + 1, NewTotal - sizeof (BIXI_RTVAR_REC));
      RtMemCopy (DstName, VariableName, NameBytes);
      RtMemCopy (DstData, OldData, OldBytes);
      RtMemCopy (DstData + OldBytes, Data, DataSize);
      mStore->UsedBytes += NewTotal;
      mStore->EntryCount++;
      RtRemoveRecordAt (ExistOff, OldTotal);
      return EFI_SUCCESS;
    }
    return EFI_OUT_OF_RESOURCES;
  }

  NewDataBytes = (UINT32)DataSize;
  NewTotal     = RtAlign8 ((UINT32)sizeof (BIXI_RTVAR_REC) + NameBytes + NewDataBytes);

  if (ExistRec != NULL) {
    UINT32  OldTotal = ExistRec->TotalBytes;
    if ((mStore->UsedBytes - OldTotal + NewTotal) > mStore->Capacity) {
      return EFI_OUT_OF_RESOURCES;
    }
    RtRemoveRecordAt (ExistOff, OldTotal);
  } else {
    if ((mStore->UsedBytes + NewTotal) > mStore->Capacity) {
      return EFI_OUT_OF_RESOURCES;
    }
  }

  DstRec             = (BIXI_RTVAR_REC *)(VOID *)(mStore->Pool + mStore->UsedBytes);
  RtMemZero (DstRec, NewTotal);
  DstRec->VendorGuid = *VendorGuid;
  DstRec->Attributes = CleanAttr;
  DstRec->NameBytes  = NameBytes;
  DstRec->DataBytes  = NewDataBytes;
  DstRec->TotalBytes = NewTotal;
  DstName            = (UINT8 *)DstRec + sizeof (BIXI_RTVAR_REC);
  DstData            = DstName + NameBytes;
  RtMemCopy (DstName, VariableName, NameBytes);
  RtMemCopy (DstData, Data, NewDataBytes);

  mStore->UsedBytes += NewTotal;
  mStore->EntryCount++;
  return EFI_SUCCESS;
}

// ---------------------------------------------------------------------------
// UEFI Runtime Variable Service Implementations
// ---------------------------------------------------------------------------

STATIC
EFI_STATUS
EFIAPI
BixiRtGetVariable (
  IN     CHAR16    *VariableName,
  IN     EFI_GUID  *VendorGuid,
  OUT    UINT32    *Attributes OPTIONAL,
  IN OUT UINTN     *DataSize,
  OUT    VOID      *Data OPTIONAL
  )
{
  BIXI_RTVAR_REC  *Rec;
  CONST UINT8     *RecData;

  if ((VariableName == NULL) || (VendorGuid == NULL) || (DataSize == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Rec = RtFindRecord (VariableName, VendorGuid, NULL);
  if ((Rec == NULL) || !RtIsVisible (Rec)) {
    return EFI_NOT_FOUND;
  }

  if (*DataSize < (UINTN)Rec->DataBytes) {
    *DataSize = Rec->DataBytes;
    if (Attributes != NULL) {
      *Attributes = Rec->Attributes;
    }
    return EFI_BUFFER_TOO_SMALL;
  }

  if (Data == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (Attributes != NULL) {
    *Attributes = Rec->Attributes;
  }
  *DataSize = Rec->DataBytes;
  RecData   = (CONST UINT8 *)Rec + sizeof (BIXI_RTVAR_REC) + Rec->NameBytes;
  RtMemCopy (Data, RecData, Rec->DataBytes);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
BixiRtGetNextVariableName (
  IN OUT UINTN     *VariableNameSize,
  IN OUT CHAR16    *VariableName,
  IN OUT EFI_GUID  *VendorGuid
  )
{
  UINT32          MaxChars;
  UINT32          InBytes;
  BOOLEAN         WantFirst;
  BOOLEAN         FoundCurrent;
  UINT32          Off;
  BIXI_RTVAR_REC  *TargetRec = NULL;
  CONST CHAR16    *TargetName;

  if ((VariableNameSize == NULL) || (VariableName == NULL) || (VendorGuid == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  if ((mStore == NULL) || (mStore->Magic != BIXI_RTVAR_MAGIC)) {
    return EFI_DEVICE_ERROR;
  }

  MaxChars = (UINT32)(*VariableNameSize / sizeof (CHAR16));
  if (MaxChars == 0) {
    return EFI_INVALID_PARAMETER;
  }
  InBytes = RtStrBytes (VariableName, MaxChars);
  if (InBytes == 0) {
    // Per UEFI 2.70 Spec 8.2: no Null terminator within VariableNameSize -> EFI_INVALID_PARAMETER
    return EFI_INVALID_PARAMETER;
  }

  WantFirst    = (BOOLEAN)(VariableName[0] == L'\0');
  FoundCurrent = FALSE;
  Off          = 0;

  while (Off + sizeof (BIXI_RTVAR_REC) <= mStore->UsedBytes) {
    BIXI_RTVAR_REC  *Rec = (BIXI_RTVAR_REC *)(VOID *)(mStore->Pool + Off);
    CONST CHAR16    *RecName;

    if ((Rec->TotalBytes < sizeof (BIXI_RTVAR_REC)) || (Off + Rec->TotalBytes > mStore->UsedBytes)) {
      break;
    }

    if (RtIsVisible (Rec)) {
      RecName = (CONST CHAR16 *)(CONST VOID *)(mStore->Pool + Off + sizeof (BIXI_RTVAR_REC));
      if (WantFirst || FoundCurrent) {
        TargetRec = Rec;
        break;
      }
      if (RtGuidEq (&Rec->VendorGuid, VendorGuid) && RtStrEq (RecName, VariableName)) {
        FoundCurrent = TRUE;
      }
    }

    Off += Rec->TotalBytes;
  }

  if (!WantFirst && !FoundCurrent) {
    return EFI_INVALID_PARAMETER;
  }
  if (TargetRec == NULL) {
    return EFI_NOT_FOUND;
  }

  if (*VariableNameSize < (UINTN)TargetRec->NameBytes) {
    *VariableNameSize = TargetRec->NameBytes;
    return EFI_BUFFER_TOO_SMALL;
  }

  TargetName        = (CONST CHAR16 *)(CONST VOID *)((CONST UINT8 *)TargetRec + sizeof (BIXI_RTVAR_REC));
  *VariableNameSize = TargetRec->NameBytes;
  RtMemCopy (VariableName, TargetName, TargetRec->NameBytes);
  RtMemCopy (VendorGuid, &TargetRec->VendorGuid, sizeof (EFI_GUID));
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
BixiRtSetVariable (
  IN CHAR16    *VariableName,
  IN EFI_GUID  *VendorGuid,
  IN UINT32    Attributes,
  IN UINTN     DataSize,
  IN VOID      *Data
  )
{
  return RtUpsertInternal (VariableName, VendorGuid, Attributes, DataSize, Data, TRUE);
}

STATIC
EFI_STATUS
EFIAPI
BixiRtQueryVariableInfo (
  IN  UINT32  Attributes,
  OUT UINT64  *MaximumVariableStorageSize,
  OUT UINT64  *RemainingVariableStorageSize,
  OUT UINT64  *MaximumVariableSize
  )
{
  if ((MaximumVariableStorageSize == NULL) ||
      (RemainingVariableStorageSize == NULL) ||
      (MaximumVariableSize == NULL))
  {
    return EFI_INVALID_PARAMETER;
  }
  if ((Attributes & (EFI_VARIABLE_HARDWARE_ERROR_RECORD |
                     EFI_VARIABLE_AUTHENTICATED_WRITE_ACCESS |
                     EFI_VARIABLE_TIME_BASED_AUTHENTICATED_WRITE_ACCESS)) != 0)
  {
    return EFI_UNSUPPORTED;
  }
  if ((mStore == NULL) || (mStore->Magic != BIXI_RTVAR_MAGIC)) {
    return EFI_DEVICE_ERROR;
  }

  *MaximumVariableStorageSize   = mStore->Capacity;
  *RemainingVariableStorageSize = (mStore->Capacity > mStore->UsedBytes)
                                    ? (UINT64)(mStore->Capacity - mStore->UsedBytes)
                                    : 0ULL;
  *MaximumVariableSize          = 65536ULL;
  return EFI_SUCCESS;
}

// ---------------------------------------------------------------------------
// ExitBootServices & SetVirtualAddressMap Events
// ---------------------------------------------------------------------------

STATIC
VOID
EFIAPI
OnExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  (void)Event;
  (void)Context;

  mAtRuntime = TRUE;
  if (mActivated && (mSavedRT != NULL)) {
    // Re-assert our runtime hooks at TPL_CALLBACK (after TPL_NOTIFY stock VariableDxe handlers)
    mSavedRT->GetVariable         = BixiRtGetVariable;
    mSavedRT->GetNextVariableName = BixiRtGetNextVariableName;
    mSavedRT->SetVariable         = BixiRtSetVariable;
    mSavedRT->QueryVariableInfo   = BixiRtQueryVariableInfo;
    RtUpdateTableCrc (&mSavedRT->Hdr);
  }
}

STATIC
VOID
EFIAPI
OnVirtualAddressChange (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_CONVERT_POINTER  ConvertFn = mConvertPointer;

  (void)Event;
  (void)Context;

  if (ConvertFn != NULL) {
    if (mStore != NULL) {
      ConvertFn (0, (VOID **)&mStore);
    }
    if (mSavedRT != NULL) {
      ConvertFn (0, (VOID **)&mSavedRT);
    }
  }
}

// ---------------------------------------------------------------------------
// Boot-Time Snapshot & Windows Boot0000 Synthesis
// ---------------------------------------------------------------------------

STATIC
EFI_DEVICE_PATH_PROTOCOL *
BuildShortHdBootFilePath (
  IN EFI_HANDLE    WinVol,
  IN CONST CHAR16  *WinPath
  )
{
  EFI_DEVICE_PATH_PROTOCOL  *VolDp;
  EFI_DEVICE_PATH_PROTOCOL  *Node;
  EFI_DEVICE_PATH_PROTOCOL  *HdNode = NULL;
  EFI_DEVICE_PATH_PROTOCOL  *FileDp;
  UINTN                     HdLen;
  UINTN                     FileDpLen;
  UINT8                     *Buf;

  VolDp = DevicePathFromHandle (WinVol);
  if (VolDp != NULL) {
    for (Node = VolDp; !IsDevicePathEnd (Node); Node = NextDevicePathNode (Node)) {
      if ((DevicePathType (Node) == MEDIA_DEVICE_PATH) &&
          (DevicePathSubType (Node) == MEDIA_HARDDRIVE_DP))
      {
        HdNode = Node;
        break;
      }
    }
  }

  if (HdNode == NULL) {
    return FileDevicePath (WinVol, WinPath);
  }

  FileDp = FileDevicePath (NULL, WinPath);
  if (FileDp == NULL) {
    return FileDevicePath (WinVol, WinPath);
  }

  HdLen     = DevicePathNodeLength (HdNode);
  FileDpLen = GetDevicePathSize (FileDp);  // Includes FilePath node + End node
  Buf       = AllocatePool (HdLen + FileDpLen);
  if (Buf == NULL) {
    FreePool (FileDp);
    return FileDevicePath (WinVol, WinPath);
  }

  CopyMem (Buf, HdNode, HdLen);
  CopyMem (Buf + HdLen, FileDp, FileDpLen);
  FreePool (FileDp);
  return (EFI_DEVICE_PATH_PROTOCOL *)(VOID *)Buf;
}

STATIC
VOID
InjectWindowsBootVariables (
  IN EFI_HANDLE    WinVol,
  IN CONST CHAR16  *WinPath
  )
{
  STATIC CONST CHAR16       Desc[] = L"Windows Boot Manager";
  EFI_DEVICE_PATH_PROTOCOL  *BootDp;
  UINTN                     DpSize;
  UINTN                     OptSize;
  UINT8                     *OptBuf;
  UINT16                    BootZero = 0x0000;
  UINT32                    NvBsRt   = EFI_VARIABLE_NON_VOLATILE |
                                       EFI_VARIABLE_BOOTSERVICE_ACCESS |
                                       EFI_VARIABLE_RUNTIME_ACCESS;
  UINT32                    BsRt     = EFI_VARIABLE_BOOTSERVICE_ACCESS |
                                       EFI_VARIABLE_RUNTIME_ACCESS;

  BootDp = BuildShortHdBootFilePath (WinVol, WinPath);
  if (BootDp != NULL) {
    DpSize  = GetDevicePathSize (BootDp);
    OptSize = sizeof (UINT32) + sizeof (UINT16) + sizeof (Desc) + DpSize;
    OptBuf  = AllocateZeroPool (OptSize);
    if ((OptBuf != NULL) && (DpSize <= 0xFFFFU)) {
      *(UINT32 *)(VOID *)(OptBuf + 0) = 0x00000001U;  // LOAD_OPTION_ACTIVE
      *(UINT16 *)(VOID *)(OptBuf + 4) = (UINT16)DpSize;
      CopyMem (OptBuf + 6, Desc, sizeof (Desc));
      CopyMem (OptBuf + 6 + sizeof (Desc), BootDp, DpSize);

      (VOID)RtUpsertInternal (L"Boot0000", &mGlobalVarGuid, NvBsRt, OptSize, OptBuf, FALSE);
      FreePool (OptBuf);
    }
    FreePool (BootDp);
  }

  (VOID)RtUpsertInternal (L"BootOrder", &mGlobalVarGuid, NvBsRt, sizeof (BootZero), &BootZero, FALSE);
  (VOID)RtUpsertInternal (L"BootCurrent", &mGlobalVarGuid, BsRt, sizeof (BootZero), &BootZero, FALSE);
}

STATIC
UINT32
SnapshotStockVariables (
  VOID
  )
{
  UINTN     NameCap  = 1024;
  CHAR16    *NameBuf = AllocateZeroPool (NameCap);
  UINTN     DataCap  = BIXI_RTVAR_MAX_SINGLE_SNAP;
  UINT8     *DataBuf = AllocateZeroPool (DataCap);
  EFI_GUID  Guid;
  UINT32    Count    = 0;
  UINTN     Guard;

  if ((NameBuf == NULL) || (DataBuf == NULL) ||
      (mOrigGetNextVariableName == NULL) || (mOrigGetVariable == NULL))
  {
    if (NameBuf != NULL) {
      FreePool (NameBuf);
    }
    if (DataBuf != NULL) {
      FreePool (DataBuf);
    }
    return 0;
  }

  ZeroMem (&Guid, sizeof (Guid));
  NameBuf[0] = L'\0';

  for (Guard = 0; Guard < 2048; Guard++) {
    UINTN       NameSz = NameCap;
    EFI_STATUS  St     = mOrigGetNextVariableName (&NameSz, NameBuf, &Guid);

    if (St == EFI_BUFFER_TOO_SMALL) {
      CHAR16  *NewName = AllocateZeroPool (NameSz + sizeof (CHAR16));
      if (NewName == NULL) {
        break;
      }
      CopyMem (NewName, NameBuf, NameCap);
      FreePool (NameBuf);
      NameBuf = NewName;
      NameCap = NameSz + sizeof (CHAR16);
      NameSz  = NameCap;
      St      = mOrigGetNextVariableName (&NameSz, NameBuf, &Guid);
    }

    if (EFI_ERROR (St)) {
      break;
    }

    {
      UINT32      Attr   = 0;
      UINTN       DataSz = DataCap;
      EFI_STATUS  Gst    = mOrigGetVariable (NameBuf, &Guid, &Attr, &DataSz, DataBuf);

      if ((Gst == EFI_SUCCESS) && (DataSz > 0) && (DataSz <= BIXI_RTVAR_MAX_SINGLE_SNAP)) {
        if ((mStore->UsedBytes + DataSz + NameSz + 64U) <= BIXI_RTVAR_SNAP_BUDGET) {
          if (!EFI_ERROR (RtUpsertInternal (NameBuf, &Guid, Attr, DataSz, DataBuf, FALSE))) {
            Count++;
          }
        }
      }
    }
  }

  FreePool (NameBuf);
  FreePool (DataBuf);
  return Count;
}

STATIC
EFI_STATUS
EFIAPI
BixiRtVarActivate (
  IN  EFI_HANDLE    WinVol,
  IN  CONST CHAR16  *WinPath,
  OUT UINT32        *OutSnapCount,
  OUT UINT32        *OutUsedBytes,
  OUT UINT32        *OutOrigRtPropMask,
  OUT UINT32        *OutNewRtPropMask
  )
{
  UINT32  SnapCount;
  UINT32  OrigMask = 0xFFFFFFFFU;
  UINT32  NewMask  = 0xFFFFFFFFU;
  UINTN   Idx;

  if ((mStore == NULL) || (gRT == NULL) || (gST == NULL)) {
    return EFI_NOT_READY;
  }

  if (mActivated) {
    return EFI_SUCCESS;
  }

  // Reset store cleanly and snapshot all valid stock PABL-FB variables
  mStore->Magic      = BIXI_RTVAR_MAGIC;
  mStore->UsedBytes  = 0;
  mStore->EntryCount = 0;

  mOrigGetVariable         = gRT->GetVariable;
  mOrigGetNextVariableName = gRT->GetNextVariableName;
  mOrigSetVariable         = gRT->SetVariable;
  mOrigQueryVariableInfo   = gRT->QueryVariableInfo;

  SnapCount = SnapshotStockVariables ();
  InjectWindowsBootVariables (WinVol, WinPath);

  // Inspect EFI_RT_PROPERTIES_TABLE if published by PABL-FB
  mOrigRtPropTable    = NULL;
  mHadOrigRtPropTable = FALSE;
  for (Idx = 0; Idx < gST->NumberOfTableEntries; Idx++) {
    if (CompareGuid (&gST->ConfigurationTable[Idx].VendorGuid, &mRtPropGuid)) {
      mOrigRtPropTable    = (EFI_RT_PROPERTIES_TABLE *)gST->ConfigurationTable[Idx].VendorTable;
      mHadOrigRtPropTable = TRUE;
      break;
    }
  }

  if ((mOrigRtPropTable != NULL) && (mRtPropOverride != NULL)) {
    OrigMask = mOrigRtPropTable->RuntimeServicesSupported;
    NewMask  = OrigMask | BIXI_RT_VAR_MASK;
    mRtPropOverride->Version                  = EFI_RT_PROPERTIES_TABLE_VERSION;
    mRtPropOverride->Length                   = sizeof (EFI_RT_PROPERTIES_TABLE);
    mRtPropOverride->RuntimeServicesSupported = NewMask;
    (VOID)gBS->InstallConfigurationTable (&mRtPropGuid, mRtPropOverride);
  }

  // Hook gRT variable pointers and update CRC32
  gRT->GetVariable         = BixiRtGetVariable;
  gRT->GetNextVariableName = BixiRtGetNextVariableName;
  gRT->SetVariable         = BixiRtSetVariable;
  gRT->QueryVariableInfo   = BixiRtQueryVariableInfo;
  RtUpdateTableCrc (&gRT->Hdr);

  mActivated = TRUE;

  if (OutSnapCount != NULL) {
    *OutSnapCount = SnapCount;
  }
  if (OutUsedBytes != NULL) {
    *OutUsedBytes = mStore->UsedBytes;
  }
  if (OutOrigRtPropMask != NULL) {
    *OutOrigRtPropMask = OrigMask;
  }
  if (OutNewRtPropMask != NULL) {
    *OutNewRtPropMask = NewMask;
  }
  return EFI_SUCCESS;
}

STATIC
VOID
EFIAPI
BixiRtVarDeactivate (
  VOID
  )
{
  if (!mActivated || mAtRuntime || (gRT == NULL)) {
    return;
  }

  gRT->GetVariable         = mOrigGetVariable;
  gRT->GetNextVariableName = mOrigGetNextVariableName;
  gRT->SetVariable         = mOrigSetVariable;
  gRT->QueryVariableInfo   = mOrigQueryVariableInfo;
  RtUpdateTableCrc (&gRT->Hdr);

  if (mHadOrigRtPropTable) {
    (VOID)gBS->InstallConfigurationTable (&mRtPropGuid, mOrigRtPropTable);
  }

  mActivated = FALSE;
}

STATIC BIXI_RTVAR_CONTROL_PROTOCOL  mCtrlProto = {
  1,
  BixiRtVarActivate,
  BixiRtVarDeactivate
};

EFI_STATUS
EFIAPI
BixiRtVarDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS            Status;
  EFI_PHYSICAL_ADDRESS  StorePhys = 0xFFFFFFFFULL;

  (void)ImageHandle;

  mSavedRT        = SystemTable->RuntimeServices;
  mConvertPointer = SystemTable->RuntimeServices->ConvertPointer;

  Status = gBS->AllocatePages (
                  AllocateMaxAddress,
                  EfiRuntimeServicesData,
                  BIXI_RTVAR_STORE_PAGES,
                  &StorePhys
                  );
  if (EFI_ERROR (Status)) {
    Status = gBS->AllocatePages (
                    AllocateAnyPages,
                    EfiRuntimeServicesData,
                    BIXI_RTVAR_STORE_PAGES,
                    &StorePhys
                    );
  }
  if (EFI_ERROR (Status)) {
    return Status;
  }

  mStore = (BIXI_RTVAR_STORE *)(VOID *)(UINTN)StorePhys;
  RtMemZero (mStore, BIXI_RTVAR_STORE_BYTES);
  mStore->Magic      = BIXI_RTVAR_MAGIC;
  mStore->UsedBytes  = 0;
  mStore->Capacity   = BIXI_RTVAR_STORE_BYTES - (UINT32)OFFSET_OF (BIXI_RTVAR_STORE, Pool);
  mStore->EntryCount = 0;

  mRtPropOverride = AllocateRuntimeZeroPool (sizeof (EFI_RT_PROPERTIES_TABLE));

  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  OnExitBootServices,
                  NULL,
                  &gEfiEventExitBootServicesGuid,
                  &mExitBsEvent
                  );
  if (EFI_ERROR (Status)) {
    gBS->FreePages (StorePhys, BIXI_RTVAR_STORE_PAGES);
    mStore = NULL;
    return Status;
  }

  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_NOTIFY,
                  OnVirtualAddressChange,
                  NULL,
                  &gEfiEventVirtualAddressChangeGuid,
                  &mVirtMapEvent
                  );
  if (EFI_ERROR (Status)) {
    gBS->CloseEvent (mExitBsEvent);
    gBS->FreePages (StorePhys, BIXI_RTVAR_STORE_PAGES);
    mStore = NULL;
    return Status;
  }

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &mCtrlHandle,
                  &mBixiRtVarControlGuid,
                  &mCtrlProto,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    gBS->CloseEvent (mVirtMapEvent);
    gBS->CloseEvent (mExitBsEvent);
    gBS->FreePages (StorePhys, BIXI_RTVAR_STORE_PAGES);
    mStore = NULL;
    return Status;
  }

  return EFI_SUCCESS;
}
