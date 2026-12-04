/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Minimal hand-written UEFI definitions (x86_64, MS ABI). Only what BOOTX64.EFI uses. */
#ifndef NTOS_EFI_H
#define NTOS_EFI_H

#include <stdint.h>
#include <stddef.h>

typedef uint64_t UINTN;
typedef uint64_t EFI_STATUS;
typedef void    *EFI_HANDLE;
typedef uint16_t CHAR16;
typedef uint64_t EFI_PHYSICAL_ADDRESS;

#define EFIAPI __attribute__((ms_abi))
#define EFI_ERR(n)               (0x8000000000000000ull | (n))
#define EFI_SUCCESS              0
#define EFI_LOAD_ERROR           EFI_ERR(1)
#define EFI_INVALID_PARAMETER    EFI_ERR(2)
#define EFI_BUFFER_TOO_SMALL     EFI_ERR(5)
#define EFI_NOT_FOUND            EFI_ERR(14)

typedef struct { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; } EFI_GUID;

typedef struct { uint64_t Signature; uint32_t Revision, HeaderSize, CRC32, Reserved; } EFI_TABLE_HEADER;

/* ---- memory ---- */
enum { AllocateAnyPages, AllocateMaxAddress, AllocateAddress };
enum {
    EfiReservedMemoryType, EfiLoaderCode, EfiLoaderData, EfiBootServicesCode, EfiBootServicesData,
    EfiRuntimeServicesCode, EfiRuntimeServicesData, EfiConventionalMemory, EfiUnusableMemory,
    EfiACPIReclaimMemory, EfiACPIMemoryNVS, EfiMemoryMappedIO, EfiMemoryMappedIOPortSpace,
    EfiPalCode, EfiPersistentMemory
};
typedef struct {
    uint32_t Type; uint32_t Pad;
    uint64_t PhysicalStart, VirtualStart, NumberOfPages, Attribute;
} EFI_MEMORY_DESCRIPTOR;

/* ---- console ---- */
typedef struct EFI_SIMPLE_TEXT_OUTPUT EFI_SIMPLE_TEXT_OUTPUT;
struct EFI_SIMPLE_TEXT_OUTPUT {
    void *Reset;
    EFI_STATUS (EFIAPI *OutputString)(EFI_SIMPLE_TEXT_OUTPUT *, const CHAR16 *);
    void *TestString, *QueryMode, *SetMode, *SetAttribute, *ClearScreen,
         *SetCursorPosition, *EnableCursor, *Mode;
};

/* ---- boot services ---- */
typedef struct EFI_BOOT_SERVICES {
    EFI_TABLE_HEADER Hdr;
    void *RaiseTPL, *RestoreTPL;
    EFI_STATUS (EFIAPI *AllocatePages)(int Type, int MemoryType, UINTN Pages, EFI_PHYSICAL_ADDRESS *Memory);
    EFI_STATUS (EFIAPI *FreePages)(EFI_PHYSICAL_ADDRESS Memory, UINTN Pages);
    EFI_STATUS (EFIAPI *GetMemoryMap)(UINTN *Size, EFI_MEMORY_DESCRIPTOR *Map, UINTN *Key, UINTN *DescSize, uint32_t *DescVer);
    void *AllocatePool, *FreePool, *CreateEvent, *SetTimer, *WaitForEvent, *SignalEvent, *CloseEvent, *CheckEvent;
    void *InstallProtocolInterface, *ReinstallProtocolInterface, *UninstallProtocolInterface;
    EFI_STATUS (EFIAPI *HandleProtocol)(EFI_HANDLE, const EFI_GUID *, void **);
    void *Reserved, *RegisterProtocolNotify, *LocateHandle, *LocateDevicePath, *InstallConfigurationTable;
    void *LoadImage, *StartImage, *Exit, *UnloadImage;
    EFI_STATUS (EFIAPI *ExitBootServices)(EFI_HANDLE, UINTN MapKey);
    void *GetNextMonotonicCount;
    EFI_STATUS (EFIAPI *Stall)(UINTN Microseconds);
    EFI_STATUS (EFIAPI *SetWatchdogTimer)(UINTN, uint64_t, UINTN, const CHAR16 *);
    void *ConnectController, *DisconnectController, *OpenProtocol, *CloseProtocol,
         *OpenProtocolInformation, *ProtocolsPerHandle, *LocateHandleBuffer;
    EFI_STATUS (EFIAPI *LocateProtocol)(const EFI_GUID *, void *Registration, void **Interface);
} EFI_BOOT_SERVICES;

typedef struct { EFI_GUID VendorGuid; void *VendorTable; } EFI_CONFIGURATION_TABLE;

typedef struct {
    EFI_TABLE_HEADER Hdr;
    CHAR16 *FirmwareVendor; uint32_t FirmwareRevision; uint32_t Pad;
    EFI_HANDLE ConsoleInHandle; void *ConIn;
    EFI_HANDLE ConsoleOutHandle; EFI_SIMPLE_TEXT_OUTPUT *ConOut;
    EFI_HANDLE StandardErrorHandle; EFI_SIMPLE_TEXT_OUTPUT *StdErr;
    void *RuntimeServices;
    EFI_BOOT_SERVICES *BootServices;
    UINTN NumberOfTableEntries;
    EFI_CONFIGURATION_TABLE *ConfigurationTable;
} EFI_SYSTEM_TABLE;

/* ---- loaded image ---- */
typedef struct {
    uint32_t Revision; uint32_t Pad;
    EFI_HANDLE ParentHandle; EFI_SYSTEM_TABLE *SystemTable; EFI_HANDLE DeviceHandle;
    void *FilePath, *Reserved;
    uint32_t LoadOptionsSize; uint32_t Pad2; void *LoadOptions;
    void *ImageBase; uint64_t ImageSize;
    uint32_t ImageCodeType, ImageDataType; void *Unload;
} EFI_LOADED_IMAGE;

/* ---- file system ---- */
typedef struct EFI_FILE EFI_FILE;
struct EFI_FILE {
    uint64_t Revision;
    EFI_STATUS (EFIAPI *Open)(EFI_FILE *, EFI_FILE **New, const CHAR16 *Name, uint64_t Mode, uint64_t Attr);
    EFI_STATUS (EFIAPI *Close)(EFI_FILE *);
    void *Delete;
    EFI_STATUS (EFIAPI *Read)(EFI_FILE *, UINTN *Size, void *Buf);
    void *Write, *GetPosition, *SetPosition;
    EFI_STATUS (EFIAPI *GetInfo)(EFI_FILE *, const EFI_GUID *, UINTN *Size, void *Buf);
};
typedef struct EFI_SIMPLE_FS {
    uint64_t Revision;
    EFI_STATUS (EFIAPI *OpenVolume)(struct EFI_SIMPLE_FS *, EFI_FILE **Root);
} EFI_SIMPLE_FS;
#define EFI_FILE_MODE_READ 1ull

/* ---- block I/O (only to read the boot sector of the volume we came from) ---- */
typedef struct {
    uint32_t MediaId; uint8_t RemovableMedia, MediaPresent, LogicalPartition, ReadOnly, WriteCaching;
    uint8_t Pad[3]; uint32_t BlockSize, IoAlign; uint32_t Pad2; uint64_t LastBlock;
} EFI_BLOCK_IO_MEDIA;
typedef struct EFI_BLOCK_IO {
    uint64_t Revision; EFI_BLOCK_IO_MEDIA *Media; void *Reset;
    EFI_STATUS (EFIAPI *ReadBlocks)(struct EFI_BLOCK_IO *, uint32_t MediaId, uint64_t Lba, UINTN Size, void *Buf);
    void *WriteBlocks, *FlushBlocks;
} EFI_BLOCK_IO;

/* ---- graphics output ---- */
typedef struct {
    uint32_t Version, HorizontalResolution, VerticalResolution, PixelFormat;
    uint32_t RedMask, GreenMask, BlueMask, ReservedMask;
    uint32_t PixelsPerScanLine;
} EFI_GOP_MODE_INFO;
enum { PixelRedGreenBlueReserved8BitPerColor, PixelBlueGreenRedReserved8BitPerColor,
       PixelBitMask, PixelBltOnly };
typedef struct EFI_GOP EFI_GOP;
typedef struct {
    uint32_t MaxMode, Mode; EFI_GOP_MODE_INFO *Info; UINTN SizeOfInfo;
    EFI_PHYSICAL_ADDRESS FrameBufferBase; UINTN FrameBufferSize;
} EFI_GOP_MODE;
struct EFI_GOP {
    EFI_STATUS (EFIAPI *QueryMode)(EFI_GOP *, uint32_t, UINTN *, EFI_GOP_MODE_INFO **);
    EFI_STATUS (EFIAPI *SetMode)(EFI_GOP *, uint32_t);
    void *Blt;
    EFI_GOP_MODE *Mode;
};

#endif
