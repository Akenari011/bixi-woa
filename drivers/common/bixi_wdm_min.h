/*
 * Clean-room minimal Windows ARM64 WDM + HID Minidriver ABI definitions
 * for cross-compiling bixi-woa kernel drivers on Linux with Clang/LLD.
 *
 * All struct layouts and offsets are verified with compile-time _Static_assert
 * against the 64-bit Windows ARM64 (LLP64) kernel ABI.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#ifndef BIXI_WDM_MIN_H_
#define BIXI_WDM_MIN_H_

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

typedef void VOID, *PVOID;
typedef const void *PCVOID;
typedef uint8_t UCHAR, *PUCHAR, BOOLEAN, *PBOOLEAN, BYTE;
typedef int8_t CCHAR, CHAR, *PCHAR;
typedef uint16_t USHORT, *PUSHORT, WCHAR, *PWCHAR, *PWSTR;
typedef const uint16_t *PCWSTR;
typedef int16_t SHORT;
typedef uint32_t ULONG, *PULONG, DWORD;
typedef int32_t LONG, *PLONG, NTSTATUS;
typedef uint64_t ULONGLONG, ULONG_PTR, *PULONG_PTR, SIZE_T, *PSIZE_T, KSPIN_LOCK, *PKSPIN_LOCK;
typedef int64_t LONGLONG, LONG_PTR;
typedef UCHAR KIRQL, *PKIRQL;
typedef PVOID HANDLE, *PHANDLE;
typedef ULONG ACCESS_MASK;

#define TRUE  ((BOOLEAN)1)
#define FALSE ((BOOLEAN)0)
#ifndef NULL
#define NULL ((PVOID)0)
#endif

#define NTAPI
#define CDECL
#define DECLSPEC_IMPORT __declspec(dllimport)
#define UNREFERENCED_PARAMETER(x) ((void)(x))

/* NTSTATUS codes */
#define STATUS_SUCCESS                   ((NTSTATUS)0x00000000L)
#define STATUS_PENDING                   ((NTSTATUS)0x00000103L)
#define STATUS_MORE_PROCESSING_REQUIRED  ((NTSTATUS)0xC0000016L)
#define STATUS_INVALID_PARAMETER         ((NTSTATUS)0xC000000DL)
#define STATUS_NO_SUCH_DEVICE            ((NTSTATUS)0xC000000EL)
#define STATUS_BUFFER_TOO_SMALL          ((NTSTATUS)0xC0000023L)
#define STATUS_INSUFFICIENT_RESOURCES    ((NTSTATUS)0xC000009AL)
#define STATUS_NOT_SUPPORTED             ((NTSTATUS)0xC00000BBL)
#define STATUS_CANCELLED                 ((NTSTATUS)0xC0000120L)
#define STATUS_DELETE_PENDING            ((NTSTATUS)0xC0000056L)
#define STATUS_UNSUCCESSFUL              ((NTSTATUS)0xC0000001L)
#define NT_SUCCESS(s)                    (((NTSTATUS)(s)) >= 0)

/* Basic structures */
typedef union _LARGE_INTEGER {
    struct {
        ULONG LowPart;
        LONG  HighPart;
    };
    LONGLONG QuadPart;
} LARGE_INTEGER, *PLARGE_INTEGER;

typedef LARGE_INTEGER PHYSICAL_ADDRESS, *PPHYSICAL_ADDRESS;

typedef struct _LIST_ENTRY {
    struct _LIST_ENTRY *Flink;
    struct _LIST_ENTRY *Blink;
} LIST_ENTRY, *PLIST_ENTRY;

typedef struct _UNICODE_STRING {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR  Buffer;
} UNICODE_STRING, *PUNICODE_STRING;
typedef const UNICODE_STRING *PCUNICODE_STRING;

typedef struct _OBJECT_ATTRIBUTES {
    ULONG           Length;
    HANDLE          RootDirectory;
    PUNICODE_STRING ObjectName;
    ULONG           Attributes;
    PVOID           SecurityDescriptor;
    PVOID           SecurityQualityOfService;
} OBJECT_ATTRIBUTES, *POBJECT_ATTRIBUTES;

typedef struct _IO_STATUS_BLOCK {
    union {
        NTSTATUS Status;
        PVOID    Pointer;
    };
    ULONG_PTR Information;
} IO_STATUS_BLOCK, *PIO_STATUS_BLOCK;

typedef struct _DISPATCHER_HEADER {
    UCHAR Type;
    UCHAR Reserved[3];
    LONG  SignalState;
    LIST_ENTRY WaitListHead;
} DISPATCHER_HEADER;

typedef struct _KEVENT {
    DISPATCHER_HEADER Header;
} KEVENT, *PKEVENT;

typedef enum _EVENT_TYPE {
    NotificationEvent = 0,
    SynchronizationEvent = 1
} EVENT_TYPE;

typedef enum _KWAIT_REASON {
    Executive = 0
} KWAIT_REASON;

typedef enum _MODE {
    KernelMode = 0,
    UserMode = 1
} KPROCESSOR_MODE;

typedef enum _MEMORY_CACHING_TYPE {
    MmNonCached = 0,
    MmCached = 1,
    MmWriteCombined = 2
} MEMORY_CACHING_TYPE;

typedef enum _POOL_TYPE {
    NonPagedPool = 0,
    PagedPool = 1,
    NonPagedPoolNx = 512
} POOL_TYPE;

/* Forward declarations */
struct _DRIVER_OBJECT;
struct _DEVICE_OBJECT;
struct _IRP;
struct _IO_STACK_LOCATION;
struct _IO_CSQ;
struct _IO_CSQ_IRP_CONTEXT;

typedef struct _DRIVER_OBJECT DRIVER_OBJECT, *PDRIVER_OBJECT;
typedef struct _DEVICE_OBJECT DEVICE_OBJECT, *PDEVICE_OBJECT;
typedef struct _IRP IRP, *PIRP;
typedef struct _IO_STACK_LOCATION IO_STACK_LOCATION, *PIO_STACK_LOCATION;
typedef struct _IO_CSQ IO_CSQ, *PIO_CSQ;
typedef struct _IO_CSQ_IRP_CONTEXT IO_CSQ_IRP_CONTEXT, *PIO_CSQ_IRP_CONTEXT;

typedef NTSTATUS (*PDRIVER_DISPATCH)(PDEVICE_OBJECT DeviceObject, PIRP Irp);
typedef NTSTATUS (*PDRIVER_ADD_DEVICE)(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT PhysicalDeviceObject);
typedef VOID (*PDRIVER_UNLOAD)(PDRIVER_OBJECT DriverObject);
typedef VOID (*PDRIVER_CANCEL)(PDEVICE_OBJECT DeviceObject, PIRP Irp);
typedef NTSTATUS (*PIO_COMPLETION_ROUTINE)(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context);
typedef VOID (*PKSTART_ROUTINE)(PVOID StartContext);

/* IRP major / minor codes */
#define IRP_MJ_CREATE                   0x00
#define IRP_MJ_CLOSE                    0x02
#define IRP_MJ_DEVICE_CONTROL           0x0E
#define IRP_MJ_INTERNAL_DEVICE_CONTROL  0x0F
#define IRP_MJ_CLEANUP                  0x12
#define IRP_MJ_POWER                    0x16
#define IRP_MJ_SYSTEM_CONTROL           0x17
#define IRP_MJ_PNP                      0x1B
#define IRP_MJ_MAXIMUM_FUNCTION         0x1B

#define IRP_MN_START_DEVICE             0x00
#define IRP_MN_QUERY_REMOVE_DEVICE      0x01
#define IRP_MN_REMOVE_DEVICE            0x02
#define IRP_MN_CANCEL_REMOVE_DEVICE     0x03
#define IRP_MN_STOP_DEVICE              0x04
#define IRP_MN_QUERY_STOP_DEVICE        0x05
#define IRP_MN_CANCEL_STOP_DEVICE       0x06
#define IRP_MN_SURPRISE_REMOVAL         0x17

#define SL_PENDING_RETURNED             0x01
#define SL_INVOKE_ON_CANCEL             0x20
#define SL_INVOKE_ON_SUCCESS            0x40
#define SL_INVOKE_ON_ERROR              0x80

#define DO_DEVICE_INITIALIZING          0x00000080
#define IO_NO_INCREMENT                 0

/* DRIVER_EXTENSION (size 0x28) */
typedef struct _DRIVER_EXTENSION {
    PDRIVER_OBJECT     DriverObject;
    PDRIVER_ADD_DEVICE AddDevice;
    ULONG              Count;
    UNICODE_STRING     ServiceKeyName;
} DRIVER_EXTENSION, *PDRIVER_EXTENSION;

/* DRIVER_OBJECT (size 0x150 on 64-bit) */
struct _DRIVER_OBJECT {
    SHORT             Type;
    SHORT             Size;
    PDEVICE_OBJECT    DeviceObject;
    ULONG             Flags;
    PVOID             DriverStart;
    ULONG             DriverSize;
    PVOID             DriverSection;
    PDRIVER_EXTENSION DriverExtension;      /* +0x30 */
    UNICODE_STRING    DriverName;           /* +0x38 */
    PUNICODE_STRING   HardwareDatabase;     /* +0x48 */
    PVOID             FastIoDispatch;       /* +0x50 */
    PVOID             DriverInit;           /* +0x58 */
    PVOID             DriverStartIo;        /* +0x60 */
    PDRIVER_UNLOAD    DriverUnload;         /* +0x68 */
    PDRIVER_DISPATCH  MajorFunction[IRP_MJ_MAXIMUM_FUNCTION + 1]; /* +0x70 */
};

/* DEVICE_OBJECT (minimal exact prefix up to StackSize, size 0x148) */
struct _DEVICE_OBJECT {
    SHORT          Type;                    /* +0x00 */
    USHORT         Size;                    /* +0x02 */
    LONG           ReferenceCount;          /* +0x04 */
    PDRIVER_OBJECT DriverObject;            /* +0x08 */
    PDEVICE_OBJECT NextDevice;              /* +0x10 */
    PDEVICE_OBJECT AttachedDevice;          /* +0x18 */
    PIRP           CurrentIrp;              /* +0x20 */
    PVOID          Timer;                   /* +0x28 */
    ULONG          Flags;                   /* +0x30 */
    ULONG          Characteristics;         /* +0x34 */
    PVOID          Vpb;                     /* +0x38 */
    PVOID          DeviceExtension;         /* +0x40 */
    ULONG          DeviceType;              /* +0x48 */
    CCHAR          StackSize;               /* +0x4C */
    UCHAR          ReservedTail[0x148 - 0x4D];
};

/* IO_STACK_LOCATION (size 0x48 on 64-bit) */
struct _IO_STACK_LOCATION {
    UCHAR MajorFunction;                    /* +0x00 */
    UCHAR MinorFunction;                    /* +0x01 */
    UCHAR Flags;                            /* +0x02 */
    UCHAR Control;                          /* +0x03 */
    UCHAR Pad0[4];                          /* +0x04 */
    union {
        struct {
            ULONG OutputBufferLength;       /* +0x08 */
            ULONG PadOut;
            ULONG InputBufferLength;        /* +0x10 */
            ULONG PadIn;
            ULONG IoControlCode;            /* +0x18 */
            ULONG PadCode;
            PVOID Type3InputBuffer;         /* +0x20 */
        } DeviceIoControl;
        struct {
            PVOID AllocatedResources;       /* +0x08 */
            PVOID AllocatedResourcesTranslated; /* +0x10 */
        } StartDevice;
        struct {
            ULONG         Length;           /* +0x08 */
            ULONG         PadLen;           /* +0x0C (64-bit POINTER_ALIGNMENT for Key) */
            ULONG         Key;              /* +0x10 */
            ULONG         Flags;            /* +0x14 */
            LARGE_INTEGER ByteOffset;       /* +0x18 */
        } Read;
        struct {
            ULONG         Length;           /* +0x08 */
            ULONG         PadLen;           /* +0x0C (64-bit POINTER_ALIGNMENT for Key) */
            ULONG         Key;              /* +0x10 */
            ULONG         Flags;            /* +0x14 */
            LARGE_INTEGER ByteOffset;       /* +0x18 */
        } Write;
        struct {
            PVOID Arg1;
            PVOID Arg2;
            PVOID Arg3;
            PVOID Arg4;
        } Others;
    } Parameters;                           /* +0x08..0x27 */
    PDEVICE_OBJECT         DeviceObject;    /* +0x28 */
    PVOID                  FileObject;      /* +0x30 */
    PIO_COMPLETION_ROUTINE CompletionRoutine; /* +0x38 */
    PVOID                  Context;         /* +0x40 */
};

/* MDL (size 0x30 on 64-bit Windows) */
typedef struct _MDL {
    struct _MDL *Next;                      /* +0x00 */
    SHORT        Size;                      /* +0x08 */
    SHORT        MdlFlags;                  /* +0x0A */
    USHORT       AllocationProcessorNumber; /* +0x0C */
    USHORT       Reserved;                  /* +0x0E */
    PVOID        Process;                   /* +0x10 */
    PVOID        MappedSystemVa;            /* +0x18 */
    PVOID        StartVa;                   /* +0x20 */
    ULONG        ByteCount;                 /* +0x28 */
    ULONG        ByteOffset;                /* +0x2C */
} MDL, *PMDL;

#define STATUS_MEDIA_WRITE_PROTECTED    ((NTSTATUS)0xC00000A2L)
#define IRP_MJ_READ                     0x03
#define IRP_MJ_WRITE                    0x04
#define IRP_MN_DEVICE_USAGE_NOTIFICATION 0x16
#define SL_OVERRIDE_VERIFY_VOLUME       0x02
#define DO_BUFFERED_IO                  0x00000004UL
#define DO_DIRECT_IO                    0x00000010UL
#define DO_POWER_PAGABLE                0x00002000UL
#define FILE_DEVICE_DISK                0x00000007UL
#define FILE_DEVICE_SECURE_OPEN         0x00000100UL
#define MDL_MAPPED_TO_SYSTEM_VA         0x0001
#define MDL_SOURCE_IS_NONPAGED_POOL     0x0004
#define NormalPagePriority              16UL
#define MdlMappingNoExecute             0x40000000UL

/* IRP (size 0xD0 on 64-bit) */
struct _IRP {
    SHORT           Type;                   /* +0x00 */
    USHORT          Size;                   /* +0x02 */
    ULONG           Pad0;                   /* +0x04 */
    PVOID           MdlAddress;             /* +0x08 */
    ULONG           Flags;                  /* +0x10 */
    ULONG           Pad1;                   /* +0x14 */
    union {
        PIRP  MasterIrp;
        LONG  IrpCount;
        PVOID SystemBuffer;
    } AssociatedIrp;                        /* +0x18 */
    LIST_ENTRY      ThreadListEntry;        /* +0x20 */
    IO_STATUS_BLOCK IoStatus;               /* +0x30 */
    CCHAR           RequestorMode;          /* +0x40 */
    BOOLEAN         PendingReturned;        /* +0x41 */
    CCHAR           StackCount;             /* +0x42 */
    CCHAR           CurrentLocation;        /* +0x43 */
    BOOLEAN         Cancel;                 /* +0x44 */
    KIRQL           CancelIrql;             /* +0x45 */
    CCHAR           ApcEnvironment;         /* +0x46 */
    UCHAR           AllocationFlags;        /* +0x47 */
    PIO_STATUS_BLOCK UserIosb;              /* +0x48 */
    PKEVENT         UserEvent;              /* +0x50 */
    UCHAR           OverlayPad[0x10];       /* +0x58 */
    PDRIVER_CANCEL  CancelRoutine;          /* +0x68 */
    PVOID           UserBuffer;             /* +0x70 */
    union {
        struct {
            union {
                UCHAR DeviceQueueEntry[0x18];
                PVOID DriverContext[4];     /* +0x78 */
            };
            PVOID      Thread;              /* +0x98 */
            PCHAR      AuxiliaryBuffer;     /* +0xA0 */
            LIST_ENTRY ListEntry;           /* +0xA8 */
            PIO_STACK_LOCATION CurrentStackLocation; /* +0xB8 */
            PVOID      OriginalFileObject;  /* +0xC0 */
        } Overlay;
        UCHAR RawTail[0x58];                /* +0x78..0xCF */
    } Tail;
};

/* IO_CSQ (size 0x40 on 64-bit) */
typedef VOID (*PIO_CSQ_INSERT_IRP)(PIO_CSQ Csq, PIRP Irp);
typedef VOID (*PIO_CSQ_REMOVE_IRP)(PIO_CSQ Csq, PIRP Irp);
typedef PIRP (*PIO_CSQ_PEEK_NEXT_IRP)(PIO_CSQ Csq, PIRP Irp, PVOID PeekContext);
typedef VOID (*PIO_CSQ_ACQUIRE_LOCK)(PIO_CSQ Csq, PKIRQL Irql);
typedef VOID (*PIO_CSQ_RELEASE_LOCK)(PIO_CSQ Csq, KIRQL Irql);
typedef VOID (*PIO_CSQ_COMPLETE_CANCELED_IRP)(PIO_CSQ Csq, PIRP Irp);

struct _IO_CSQ {
    ULONG                         Type;
    PIO_CSQ_INSERT_IRP            CsqInsertIrp;
    PIO_CSQ_REMOVE_IRP            CsqRemoveIrp;
    PIO_CSQ_PEEK_NEXT_IRP         CsqPeekNextIrp;
    PIO_CSQ_ACQUIRE_LOCK          CsqAcquireLock;
    PIO_CSQ_RELEASE_LOCK          CsqReleaseLock;
    PIO_CSQ_COMPLETE_CANCELED_IRP CsqCompleteCanceledIrp;
    PVOID                         ReservePointer;
};

struct _IO_CSQ_IRP_CONTEXT {
    ULONG   Type;
    PIRP    Irp;
    PIO_CSQ Csq;
};

/* HID Minidriver structures & IOCTLs */
#define HID_REVISION 1

typedef struct _HID_MINIDRIVER_REGISTRATION {
    ULONG           Revision;               /* +0x00 */
    PDRIVER_OBJECT  DriverObject;           /* +0x08 */
    PUNICODE_STRING RegistryPath;           /* +0x10 */
    ULONG           DeviceExtensionSize;    /* +0x18 */
    BOOLEAN         DevicesArePolled;       /* +0x1C */
    UCHAR           Reserved[3];            /* +0x1D */
} HID_MINIDRIVER_REGISTRATION, *PHID_MINIDRIVER_REGISTRATION;

typedef struct _HID_DEVICE_EXTENSION {
    PDEVICE_OBJECT PhysicalDeviceObject;    /* +0x00 */
    PDEVICE_OBJECT NextDeviceObject;        /* +0x08 */
    PVOID          MiniDeviceExtension;     /* +0x10 */
} HID_DEVICE_EXTENSION, *PHID_DEVICE_EXTENSION;

#pragma pack(push, 1)
typedef struct _HID_DESCRIPTOR {
    UCHAR  bLength;
    UCHAR  bDescriptorType;
    USHORT bcdHID;
    UCHAR  bCountry;
    UCHAR  bNumDescriptors;
    struct {
        UCHAR  bReportType;
        USHORT wReportLength;
    } DescriptorList[1];
} HID_DESCRIPTOR, *PHID_DESCRIPTOR;
#pragma pack(pop)

typedef struct _HID_DEVICE_ATTRIBUTES {
    ULONG  Size;
    USHORT VendorID;
    USHORT ProductID;
    USHORT VersionNumber;
    USHORT Reserved[11];
} HID_DEVICE_ATTRIBUTES, *PHID_DEVICE_ATTRIBUTES;

typedef struct _HID_XFER_PACKET {
    PUCHAR reportBuffer;
    ULONG  reportBufferLen;
    UCHAR  reportId;
} HID_XFER_PACKET, *PHID_XFER_PACKET;

#define HID_HID_DESCRIPTOR_TYPE                 0x21
#define HID_REPORT_DESCRIPTOR_TYPE              0x22

#define IOCTL_HID_GET_DEVICE_DESCRIPTOR         0x000B0003U
#define IOCTL_HID_GET_REPORT_DESCRIPTOR         0x000B0007U
#define IOCTL_HID_READ_REPORT                   0x000B000BU
#define IOCTL_HID_WRITE_REPORT                  0x000B000FU
#define IOCTL_HID_GET_STRING                    0x000B0013U
#define IOCTL_HID_ACTIVATE_DEVICE               0x000B001FU
#define IOCTL_HID_DEACTIVATE_DEVICE             0x000B0023U
#define IOCTL_HID_GET_DEVICE_ATTRIBUTES         0x000B0027U
#define IOCTL_HID_SEND_IDLE_NOTIFICATION_REQUEST 0x000B002BU
#define IOCTL_HID_GET_FEATURE                   0x000B0192U
#define IOCTL_HID_SET_FEATURE                   0x000B0191U

#define HID_STRING_ID_IMANUFACTURER             0x0EU
#define HID_STRING_ID_IPRODUCT                  0x0FU
#define HID_STRING_ID_ISERIALNUMBER             0x10U

/* Windows Battery Miniclass Driver ABI (batclass.h / poclass.h) */
#define FILE_DEVICE_BATTERY                     0x00000029UL
#define BATTERY_CLASS_MAJOR_VERSION             0x0001
#define BATTERY_CLASS_MINOR_VERSION             0x0000
#define BATTERY_CLASS_MINOR_VERSION_1           0x0001

#define BATTERY_TAG_INVALID                     0UL
#define BATTERY_UNKNOWN_CAPACITY                0xFFFFFFFFUL
#define BATTERY_UNKNOWN_VOLTAGE                 0xFFFFFFFFUL
#define BATTERY_UNKNOWN_TIME                    0xFFFFFFFFUL
#define BATTERY_UNKNOWN_RATE                    ((LONG)0x80000000L)

#define BATTERY_SYSTEM_BATTERY                  0x80000000UL
#define BATTERY_CAPACITY_RELATIVE               0x40000000UL
#define BATTERY_IS_SHORT_TERM                   0x20000000UL

#define BATTERY_POWER_ON_LINE                   0x00000001UL
#define BATTERY_DISCHARGING                     0x00000002UL
#define BATTERY_CHARGING                        0x00000004UL
#define BATTERY_CRITICAL                        0x00000008UL

#define STATUS_INVALID_DEVICE_REQUEST           ((NTSTATUS)0xC0000010L)

typedef enum _BATTERY_QUERY_INFORMATION_LEVEL {
    BatteryInformation = 0,
    BatteryGranularityInformation = 1,
    BatteryTemperature = 2,
    BatteryEstimatedTime = 3,
    BatteryDeviceName = 4,
    BatteryManufactureDate = 5,
    BatteryManufactureName = 6,
    BatteryUniqueID = 7,
    BatterySerialNumber = 8
} BATTERY_QUERY_INFORMATION_LEVEL;

typedef enum _BATTERY_SET_INFORMATION_LEVEL {
    BatteryCriticalBias = 0,
    BatteryCharge = 1,
    BatteryDischarge = 2,
    BatteryChargingSource = 3,
    BatteryChargerId = 4,
    BatteryChargerStatus = 5
} BATTERY_SET_INFORMATION_LEVEL;

typedef struct _BATTERY_INFORMATION {
    ULONG Capabilities;
    UCHAR Technology;
    UCHAR Reserved[3];
    UCHAR Chemistry[4];
    ULONG DesignedCapacity;
    ULONG FullChargedCapacity;
    ULONG DefaultAlert1;
    ULONG DefaultAlert2;
    ULONG CriticalBias;
    ULONG CycleCount;
} BATTERY_INFORMATION, *PBATTERY_INFORMATION;

typedef struct _BATTERY_REPORTING_SCALE {
    ULONG Granularity;
    ULONG Capacity;
} BATTERY_REPORTING_SCALE, *PBATTERY_REPORTING_SCALE;

typedef struct _BATTERY_MANUFACTURE_DATE {
    UCHAR  Day;
    UCHAR  Month;
    USHORT Year;
} BATTERY_MANUFACTURE_DATE, *PBATTERY_MANUFACTURE_DATE;

typedef struct _BATTERY_STATUS {
    ULONG PowerState;
    ULONG Capacity;
    ULONG Voltage;
    LONG  Rate;
} BATTERY_STATUS, *PBATTERY_STATUS;

typedef struct _BATTERY_NOTIFY {
    ULONG PowerState;
    ULONG LowCapacity;
    ULONG HighCapacity;
} BATTERY_NOTIFY, *PBATTERY_NOTIFY;

typedef NTSTATUS (*BCLASS_QUERY_TAG)(PVOID Context, PULONG BatteryTag);
typedef NTSTATUS (*BCLASS_QUERY_INFORMATION)(
    PVOID Context,
    ULONG BatteryTag,
    BATTERY_QUERY_INFORMATION_LEVEL Level,
    LONG AtRate,
    PVOID Buffer,
    ULONG BufferLength,
    PULONG ReturnedLength);
typedef NTSTATUS (*BCLASS_SET_INFORMATION)(
    PVOID Context,
    ULONG BatteryTag,
    BATTERY_SET_INFORMATION_LEVEL Level,
    PVOID Buffer);
typedef NTSTATUS (*BCLASS_QUERY_STATUS)(
    PVOID Context,
    ULONG BatteryTag,
    PBATTERY_STATUS BatteryStatus);
typedef NTSTATUS (*BCLASS_SET_STATUS_NOTIFY)(
    PVOID Context,
    ULONG BatteryTag,
    PBATTERY_NOTIFY BatteryNotify);
typedef NTSTATUS (*BCLASS_DISABLE_STATUS_NOTIFY)(PVOID Context);

typedef struct _BATTERY_MINIPORT_INFO {
    USHORT                       MajorVersion;
    USHORT                       MinorVersion;
    PVOID                        Context;
    BCLASS_QUERY_TAG             QueryTag;
    BCLASS_QUERY_INFORMATION     QueryInformation;
    BCLASS_SET_INFORMATION       SetInformation;
    BCLASS_QUERY_STATUS          QueryStatus;
    BCLASS_SET_STATUS_NOTIFY     SetStatusNotify;
    BCLASS_DISABLE_STATUS_NOTIFY DisableStatusNotify;
    PDEVICE_OBJECT               Pdo;
    PUNICODE_STRING              DeviceName;
} BATTERY_MINIPORT_INFO, *PBATTERY_MINIPORT_INFO;

typedef struct _BATTERY_MINIPORT_INFO_V1_1 {
    USHORT                       MajorVersion;
    USHORT                       MinorVersion;
    PVOID                        Context;
    BCLASS_QUERY_TAG             QueryTag;
    BCLASS_QUERY_INFORMATION     QueryInformation;
    BCLASS_SET_INFORMATION       SetInformation;
    BCLASS_QUERY_STATUS          QueryStatus;
    BCLASS_SET_STATUS_NOTIFY     SetStatusNotify;
    BCLASS_DISABLE_STATUS_NOTIFY DisableStatusNotify;
    PDEVICE_OBJECT               Pdo;
    PUNICODE_STRING              DeviceName;
    PDEVICE_OBJECT               Fdo;
} BATTERY_MINIPORT_INFO_V1_1, *PBATTERY_MINIPORT_INFO_V1_1;

/* File / Object constants for ZwCreateFile logging */
#define OBJ_CASE_INSENSITIVE                    0x00000040UL
#define OBJ_KERNEL_HANDLE                       0x00000200UL
#define FILE_GENERIC_WRITE                      0x40000000UL
#define SYNCHRONIZE                             0x00100000UL
#define FILE_READ_DATA                          0x00000001UL
#define FILE_WRITE_DATA                         0x00000002UL
#define FILE_APPEND_DATA                        0x00000004UL
#define FILE_SHARE_READ                         0x00000001UL
#define FILE_SHARE_WRITE                        0x00000002UL
#define FILE_OPEN                               0x00000001UL
#define FILE_OPEN_IF                            0x00000003UL
#define FILE_OVERWRITE_IF                       0x00000005UL
#define FILE_WRITE_THROUGH                      0x00000002UL
#define FILE_SYNCHRONOUS_IO_NONALERT            0x00000020UL
#define FILE_ATTRIBUTE_NORMAL                   0x00000080UL
#define THREAD_ALL_ACCESS                       0x001FFFFFUL

/* Compile-time ABI verification against Windows ARM64 (LLP64) */
_Static_assert(sizeof(UNICODE_STRING) == 0x10, "UNICODE_STRING size mismatch");
_Static_assert(sizeof(OBJECT_ATTRIBUTES) == 0x30, "OBJECT_ATTRIBUTES size mismatch");
_Static_assert(sizeof(IO_STATUS_BLOCK) == 0x10, "IO_STATUS_BLOCK size mismatch");
_Static_assert(sizeof(KEVENT) == 0x18, "KEVENT size mismatch");
_Static_assert(sizeof(DRIVER_OBJECT) == 0x150, "DRIVER_OBJECT size mismatch");
_Static_assert(offsetof(DRIVER_OBJECT, DriverExtension) == 0x30, "DRIVER_OBJECT.DriverExtension offset");
_Static_assert(offsetof(DRIVER_OBJECT, DriverUnload) == 0x68, "DRIVER_OBJECT.DriverUnload offset");
_Static_assert(offsetof(DRIVER_OBJECT, MajorFunction) == 0x70, "DRIVER_OBJECT.MajorFunction offset");
_Static_assert(offsetof(DRIVER_EXTENSION, AddDevice) == 0x08, "DRIVER_EXTENSION.AddDevice offset");
_Static_assert(sizeof(DEVICE_OBJECT) == 0x148, "DEVICE_OBJECT size mismatch");
_Static_assert(offsetof(DEVICE_OBJECT, Flags) == 0x30, "DEVICE_OBJECT.Flags offset");
_Static_assert(offsetof(DEVICE_OBJECT, DeviceExtension) == 0x40, "DEVICE_OBJECT.DeviceExtension offset");
_Static_assert(offsetof(DEVICE_OBJECT, StackSize) == 0x4C, "DEVICE_OBJECT.StackSize offset");
_Static_assert(sizeof(IO_STACK_LOCATION) == 0x48, "IO_STACK_LOCATION size mismatch");
_Static_assert(offsetof(IO_STACK_LOCATION, Parameters.Read.Length) == 0x08, "IOSL.Read.Length offset");
_Static_assert(offsetof(IO_STACK_LOCATION, Parameters.Read.Key) == 0x10, "IOSL.Read.Key offset");
_Static_assert(offsetof(IO_STACK_LOCATION, Parameters.Read.ByteOffset) == 0x18, "IOSL.Read.ByteOffset offset");
_Static_assert(offsetof(IO_STACK_LOCATION, Parameters.Write.ByteOffset) == 0x18, "IOSL.Write.ByteOffset offset");
_Static_assert(offsetof(IO_STACK_LOCATION, Parameters.DeviceIoControl.IoControlCode) == 0x18, "IOSL.IoControlCode offset");
_Static_assert(offsetof(IO_STACK_LOCATION, Parameters.DeviceIoControl.Type3InputBuffer) == 0x20, "IOSL.Type3InputBuffer offset");
_Static_assert(offsetof(IO_STACK_LOCATION, CompletionRoutine) == 0x38, "IOSL.CompletionRoutine offset");
_Static_assert(sizeof(MDL) == 0x30, "MDL size mismatch");
_Static_assert(offsetof(MDL, MdlFlags) == 0x0A, "MDL.MdlFlags offset");
_Static_assert(offsetof(MDL, MappedSystemVa) == 0x18, "MDL.MappedSystemVa offset");
_Static_assert(offsetof(MDL, ByteCount) == 0x28, "MDL.ByteCount offset");
_Static_assert(offsetof(MDL, ByteOffset) == 0x2C, "MDL.ByteOffset offset");
_Static_assert(sizeof(IRP) == 0xD0, "IRP size mismatch");
_Static_assert(offsetof(IRP, IoStatus) == 0x30, "IRP.IoStatus offset");
_Static_assert(offsetof(IRP, UserBuffer) == 0x70, "IRP.UserBuffer offset");
_Static_assert(offsetof(IRP, Tail.Overlay.ListEntry) == 0xA8, "IRP.ListEntry offset");
_Static_assert(offsetof(IRP, Tail.Overlay.CurrentStackLocation) == 0xB8, "IRP.CurrentStackLocation offset");
_Static_assert(sizeof(IO_CSQ) == 0x40, "IO_CSQ size mismatch");
_Static_assert(sizeof(HID_MINIDRIVER_REGISTRATION) == 0x20, "HID_MINIDRIVER_REGISTRATION size");
_Static_assert(sizeof(HID_DEVICE_EXTENSION) == 0x18, "HID_DEVICE_EXTENSION size");
_Static_assert(sizeof(HID_DESCRIPTOR) == 9, "HID_DESCRIPTOR size");
_Static_assert(sizeof(HID_DEVICE_ATTRIBUTES) == 0x20, "HID_DEVICE_ATTRIBUTES size");
_Static_assert(sizeof(HID_XFER_PACKET) == 0x10, "HID_XFER_PACKET size");
_Static_assert(sizeof(BATTERY_INFORMATION) == 0x24, "BATTERY_INFORMATION size");
_Static_assert(sizeof(BATTERY_STATUS) == 0x10, "BATTERY_STATUS size");
_Static_assert(sizeof(BATTERY_NOTIFY) == 0x0C, "BATTERY_NOTIFY size");
_Static_assert(sizeof(BATTERY_MINIPORT_INFO) == 0x50, "BATTERY_MINIPORT_INFO size");
_Static_assert(offsetof(BATTERY_MINIPORT_INFO, Context) == 0x08, "BATTERY_MINIPORT_INFO.Context offset");
_Static_assert(offsetof(BATTERY_MINIPORT_INFO, Pdo) == 0x40, "BATTERY_MINIPORT_INFO.Pdo offset");
_Static_assert(sizeof(BATTERY_MINIPORT_INFO_V1_1) == 0x58, "BATTERY_MINIPORT_INFO_V1_1 size");
_Static_assert(offsetof(BATTERY_MINIPORT_INFO_V1_1, Fdo) == 0x50, "BATTERY_MINIPORT_INFO_V1_1.Fdo offset");

/* Inline WDM helpers */
static inline PIO_STACK_LOCATION IoGetCurrentIrpStackLocation(PIRP Irp) {
    return Irp->Tail.Overlay.CurrentStackLocation;
}

static inline PIO_STACK_LOCATION IoGetNextIrpStackLocation(PIRP Irp) {
    return Irp->Tail.Overlay.CurrentStackLocation - 1;
}

static inline VOID IoSkipCurrentIrpStackLocation(PIRP Irp) {
    Irp->CurrentLocation++;
    Irp->Tail.Overlay.CurrentStackLocation++;
}

static inline VOID IoCopyCurrentIrpStackLocationToNext(PIRP Irp) {
    PIO_STACK_LOCATION cur = IoGetCurrentIrpStackLocation(Irp);
    PIO_STACK_LOCATION nxt = IoGetNextIrpStackLocation(Irp);
    nxt->MajorFunction = cur->MajorFunction;
    nxt->MinorFunction = cur->MinorFunction;
    nxt->Flags = cur->Flags;
    nxt->Parameters = cur->Parameters;
    nxt->FileObject = cur->FileObject;
}

static inline VOID IoSetCompletionRoutine(
    PIRP Irp,
    PIO_COMPLETION_ROUTINE Routine,
    PVOID Context,
    BOOLEAN InvokeOnSuccess,
    BOOLEAN InvokeOnError,
    BOOLEAN InvokeOnCancel)
{
    PIO_STACK_LOCATION nxt = IoGetNextIrpStackLocation(Irp);
    nxt->CompletionRoutine = Routine;
    nxt->Context = Context;
    nxt->Control = 0;
    if (InvokeOnSuccess) nxt->Control |= SL_INVOKE_ON_SUCCESS;
    if (InvokeOnError)   nxt->Control |= SL_INVOKE_ON_ERROR;
    if (InvokeOnCancel)  nxt->Control |= SL_INVOKE_ON_CANCEL;
}

static inline VOID IoMarkIrpPending(PIRP Irp) {
    IoGetCurrentIrpStackLocation(Irp)->Control |= SL_PENDING_RETURNED;
}

static inline VOID InitializeListHead(PLIST_ENTRY Head) {
    Head->Flink = Head;
    Head->Blink = Head;
}

static inline BOOLEAN IsListEmpty(const LIST_ENTRY *Head) {
    return (BOOLEAN)(Head->Flink == Head);
}

static inline VOID InsertTailList(PLIST_ENTRY Head, PLIST_ENTRY Entry) {
    PLIST_ENTRY blink = Head->Blink;
    Entry->Flink = Head;
    Entry->Blink = blink;
    blink->Flink = Entry;
    Head->Blink = Entry;
}

static inline VOID RemoveEntryList(PLIST_ENTRY Entry) {
    PLIST_ENTRY flink = Entry->Flink;
    PLIST_ENTRY blink = Entry->Blink;
    blink->Flink = flink;
    flink->Blink = blink;
}

static inline VOID InitializeObjectAttributes(
    POBJECT_ATTRIBUTES p,
    PUNICODE_STRING n,
    ULONG a,
    HANDLE r,
    PVOID s)
{
    p->Length = sizeof(OBJECT_ATTRIBUTES);
    p->RootDirectory = r;
    p->Attributes = a;
    p->ObjectName = n;
    p->SecurityDescriptor = s;
    p->SecurityQualityOfService = NULL;
}

typedef ULONG_PTR (*PKIPI_BROADCAST_WORKER)(ULONG_PTR Argument);

/* Kernel imports from ntoskrnl.exe */
DECLSPEC_IMPORT PVOID NTAPI MmMapIoSpace(PHYSICAL_ADDRESS PhysicalAddress, SIZE_T NumberOfBytes, MEMORY_CACHING_TYPE CacheType);
DECLSPEC_IMPORT VOID NTAPI MmUnmapIoSpace(PVOID BaseAddress, SIZE_T NumberOfBytes);
DECLSPEC_IMPORT PVOID NTAPI MmMapLockedPagesSpecifyCache(PMDL MemoryDescriptorList, KPROCESSOR_MODE AccessMode, MEMORY_CACHING_TYPE CacheType, PVOID RequestedAddress, ULONG BugCheckOnFailure, ULONG Priority);
DECLSPEC_IMPORT NTSTATUS NTAPI IoCreateDevice(PDRIVER_OBJECT DriverObject, ULONG DeviceExtensionSize, PUNICODE_STRING DeviceName, ULONG DeviceType, ULONG DeviceCharacteristics, BOOLEAN Exclusive, PDEVICE_OBJECT *DeviceObject);
DECLSPEC_IMPORT PDEVICE_OBJECT NTAPI IoAttachDeviceToDeviceStack(PDEVICE_OBJECT SourceDevice, PDEVICE_OBJECT TargetDevice);
DECLSPEC_IMPORT VOID NTAPI IoDetachDevice(PDEVICE_OBJECT TargetDevice);
DECLSPEC_IMPORT VOID NTAPI IoDeleteDevice(PDEVICE_OBJECT DeviceObject);
DECLSPEC_IMPORT PIRP NTAPI IoBuildDeviceIoControlRequest(ULONG IoControlCode, PDEVICE_OBJECT DeviceObject, PVOID InputBuffer, ULONG InputBufferLength, PVOID OutputBuffer, ULONG OutputBufferLength, BOOLEAN InternalDeviceIoControl, PKEVENT Event, PIO_STATUS_BLOCK IoStatusBlock);
DECLSPEC_IMPORT PIRP NTAPI IoBuildSynchronousFsdRequest(ULONG MajorFunction, PDEVICE_OBJECT DeviceObject, PVOID Buffer, ULONG Length, PLARGE_INTEGER StartingOffset, PKEVENT Event, PIO_STATUS_BLOCK IoStatusBlock);
DECLSPEC_IMPORT ULONG_PTR NTAPI KeIpiGenericCall(PKIPI_BROADCAST_WORKER BroadcastFunction, ULONG_PTR Context);
DECLSPEC_IMPORT NTSTATUS NTAPI KeDelayExecutionThread(KPROCESSOR_MODE WaitMode, BOOLEAN Alertable, PLARGE_INTEGER Interval);
DECLSPEC_IMPORT VOID NTAPI KeStallExecutionProcessor(ULONG MicroSeconds);
DECLSPEC_IMPORT VOID NTAPI KeInitializeSpinLock(PKSPIN_LOCK SpinLock);
DECLSPEC_IMPORT KIRQL NTAPI KeAcquireSpinLockRaiseToDpc(PKSPIN_LOCK SpinLock);
DECLSPEC_IMPORT VOID NTAPI KeReleaseSpinLock(PKSPIN_LOCK SpinLock, KIRQL NewIrql);
DECLSPEC_IMPORT VOID NTAPI KeInitializeEvent(PKEVENT Event, EVENT_TYPE Type, BOOLEAN State);
DECLSPEC_IMPORT LONG NTAPI KeSetEvent(PKEVENT Event, LONG Increment, BOOLEAN Wait);
DECLSPEC_IMPORT NTSTATUS NTAPI KeWaitForSingleObject(PVOID Object, KWAIT_REASON WaitReason, KPROCESSOR_MODE WaitMode, BOOLEAN Alertable, PLARGE_INTEGER Timeout);
DECLSPEC_IMPORT VOID NTAPI KeQuerySystemTimePrecise(PLARGE_INTEGER CurrentTime);
DECLSPEC_IMPORT PVOID NTAPI ExAllocatePoolWithTag(POOL_TYPE PoolType, SIZE_T NumberOfBytes, ULONG Tag);
DECLSPEC_IMPORT VOID NTAPI ExFreePoolWithTag(PVOID P, ULONG Tag);
DECLSPEC_IMPORT VOID NTAPI RtlInitUnicodeString(PUNICODE_STRING DestinationString, PCWSTR SourceString);
DECLSPEC_IMPORT VOID NTAPI IofCompleteRequest(PIRP Irp, CCHAR PriorityBoost);
DECLSPEC_IMPORT NTSTATUS NTAPI IofCallDriver(PDEVICE_OBJECT DeviceObject, PIRP Irp);
DECLSPEC_IMPORT VOID NTAPI PoStartNextPowerIrp(PIRP Irp);
DECLSPEC_IMPORT NTSTATUS NTAPI PoCallDriver(PDEVICE_OBJECT DeviceObject, PIRP Irp);
DECLSPEC_IMPORT NTSTATUS NTAPI IoCsqInitialize(PIO_CSQ Csq, PIO_CSQ_INSERT_IRP Insert, PIO_CSQ_REMOVE_IRP Remove, PIO_CSQ_PEEK_NEXT_IRP Peek, PIO_CSQ_ACQUIRE_LOCK Acquire, PIO_CSQ_RELEASE_LOCK Release, PIO_CSQ_COMPLETE_CANCELED_IRP CompleteCanceled);
DECLSPEC_IMPORT VOID NTAPI IoCsqInsertIrp(PIO_CSQ Csq, PIRP Irp, PIO_CSQ_IRP_CONTEXT Context);
DECLSPEC_IMPORT PIRP NTAPI IoCsqRemoveNextIrp(PIO_CSQ Csq, PVOID PeekContext);
DECLSPEC_IMPORT NTSTATUS NTAPI PsCreateSystemThread(PHANDLE ThreadHandle, ULONG DesiredAccess, POBJECT_ATTRIBUTES ObjectAttributes, HANDLE ProcessHandle, PVOID ClientId, PKSTART_ROUTINE StartRoutine, PVOID StartContext);
DECLSPEC_IMPORT NTSTATUS NTAPI PsTerminateSystemThread(NTSTATUS ExitStatus);
DECLSPEC_IMPORT NTSTATUS NTAPI ObReferenceObjectByHandle(HANDLE Handle, ACCESS_MASK DesiredAccess, PVOID ObjectType, KPROCESSOR_MODE AccessMode, PVOID *Object, PVOID HandleInformation);
DECLSPEC_IMPORT VOID NTAPI ObfDereferenceObject(PVOID Object);
DECLSPEC_IMPORT NTSTATUS NTAPI ZwCreateFile(PHANDLE FileHandle, ACCESS_MASK DesiredAccess, POBJECT_ATTRIBUTES ObjectAttributes, PIO_STATUS_BLOCK IoStatusBlock, PLARGE_INTEGER AllocationSize, ULONG FileAttributes, ULONG ShareAccess, ULONG CreateDisposition, ULONG CreateOptions, PVOID EaBuffer, ULONG EaLength);
DECLSPEC_IMPORT NTSTATUS NTAPI ZwReadFile(HANDLE FileHandle, HANDLE Event, PVOID ApcRoutine, PVOID ApcContext, PIO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length, PLARGE_INTEGER ByteOffset, PULONG Key);
DECLSPEC_IMPORT NTSTATUS NTAPI ZwWriteFile(HANDLE FileHandle, HANDLE Event, PVOID ApcRoutine, PVOID ApcContext, PIO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length, PLARGE_INTEGER ByteOffset, PULONG Key);
DECLSPEC_IMPORT NTSTATUS NTAPI ZwClose(HANDLE Handle);
DECLSPEC_IMPORT ULONG CDECL DbgPrint(const char *Format, ...);
DECLSPEC_IMPORT int CDECL _vsnprintf(char *Buffer, size_t Count, const char *Format, va_list ArgList);

/* HIDCLASS.SYS import */
DECLSPEC_IMPORT NTSTATUS NTAPI HidRegisterMinidriver(PHID_MINIDRIVER_REGISTRATION MinidriverRegistration);

/* BATTC.SYS imports */
DECLSPEC_IMPORT NTSTATUS NTAPI BatteryClassInitializeDevice(PBATTERY_MINIPORT_INFO MiniportInfo, PVOID *ClassData);
DECLSPEC_IMPORT NTSTATUS NTAPI BatteryClassUnload(PVOID ClassData);
DECLSPEC_IMPORT NTSTATUS NTAPI BatteryClassIoctl(PVOID ClassData, PIRP Irp);
DECLSPEC_IMPORT NTSTATUS NTAPI BatteryClassStatusNotify(PVOID ClassData);

#define IoCompleteRequest IofCompleteRequest
#define IoCallDriver      IofCallDriver
#define ObDereferenceObject ObfDereferenceObject

static inline PVOID BixiGetSystemAddressForMdlSafe(PMDL Mdl) {
    if (Mdl == NULL) {
        return NULL;
    }
    if (Mdl->MdlFlags & (MDL_MAPPED_TO_SYSTEM_VA | MDL_SOURCE_IS_NONPAGED_POOL)) {
        return Mdl->MappedSystemVa;
    }
    return MmMapLockedPagesSpecifyCache(
        Mdl, KernelMode, MmCached, NULL, FALSE, NormalPagePriority | MdlMappingNoExecute);
}

/* ARM64 MMIO helpers with device memory ordering */
static inline uint32_t BixiMmioRead32(volatile uint8_t *base, uint32_t offset) {
    uint32_t v = *(volatile uint32_t *)(base + offset);
    __asm__ __volatile__("dmb ld" ::: "memory");
    return v;
}

static inline void BixiMmioWrite32(volatile uint8_t *base, uint32_t offset, uint32_t val) {
    __asm__ __volatile__("dmb st" ::: "memory");
    *(volatile uint32_t *)(base + offset) = val;
}

static inline void BixiMmioWrite32Barrier(volatile uint8_t *base, uint32_t offset, uint32_t val) {
    __asm__ __volatile__("dsb sy" ::: "memory");
    *(volatile uint32_t *)(base + offset) = val;
    __asm__ __volatile__("dsb sy" ::: "memory");
}

#endif /* BIXI_WDM_MIN_H_ */
