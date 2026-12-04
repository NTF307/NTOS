/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* NTOS UEFI loader (BOOTX64.EFI). Same end state as the BIOS stage2: see
 * include/ntos/bootinfo.h. No gnu-efi/EDK2: headers are in efi.h. */
#include "efi.h"
#include "../common/boot.h"
#include "../../lib/lzma.h"
#include <string.h>

static const EFI_GUID GOP_GUID   = { 0x9042a9de, 0x23dc, 0x4a38, { 0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a } };
static const EFI_GUID IMG_GUID   = { 0x5B1B31A1, 0x9562, 0x11d2, { 0x8E, 0x3F, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B } };
static const EFI_GUID SFS_GUID   = { 0x964E5B22, 0x6459, 0x11D2, { 0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B } };
static const EFI_GUID BIO_GUID   = { 0x964E5B21, 0x6459, 0x11D2, { 0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B } };
static const EFI_GUID FINFO_GUID = { 0x09576e92, 0x6d3f, 0x11d2, { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } };
static const EFI_GUID ACPI2_GUID = { 0x8868e871, 0xe4f1, 0x11d3, { 0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81 } };
static const EFI_GUID ACPI1_GUID = { 0xeb9d2d30, 0x2d88, 0x11d3, { 0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d } };

#define KERNEL_PHYS   0x100000ull
#define MMAP_PAGES    16
#define PT_PAGES      64
#define STACK_PAGES   32
#define EFIMAP_PAGES  64

static EFI_SYSTEM_TABLE *ST;
static EFI_BOOT_SERVICES *BS;

static void say(const CHAR16 *s) { if (ST->ConOut) ST->ConOut->OutputString(ST->ConOut, s); }


static int guid_eq(const EFI_GUID *a, const EFI_GUID *b) { return memcmp(a, b, sizeof *a) == 0; }

static void *alloc_pages(UINTN pages, int type, uint64_t max_addr, int exact)
{
    EFI_PHYSICAL_ADDRESS a = max_addr;
    if (BS->AllocatePages(exact ? AllocateAddress : AllocateMaxAddress, type, pages, &a)) return 0;
    return (void *)(uintptr_t)a;
}

static EFI_STATUS read_file(EFI_FILE *root, const CHAR16 *name, void **buf, uint64_t *size)
{
    EFI_FILE *f;
    EFI_STATUS st = root->Open(root, &f, name, EFI_FILE_MODE_READ, 0);
    if (st) return st;
    static uint64_t info[64];
    UINTN isz = sizeof info;
    st = f->GetInfo(f, &FINFO_GUID, &isz, info);
    if (st) { f->Close(f); return st; }
    uint64_t fsz = info[1];                              /* EFI_FILE_INFO.FileSize */
    void *mem = alloc_pages((fsz + 4095) / 4096 + 1, EfiLoaderData, 0xFFFFFFFFull, 0);
    if (!mem) { f->Close(f); return EFI_BUFFER_TOO_SMALL; }
    UINTN n = fsz;
    st = f->Read(f, &n, mem);
    f->Close(f);
    if (st || n != fsz) return st ? st : EFI_LOAD_ERROR;
    *buf = mem; *size = fsz;
    return EFI_SUCCESS;
}

/* NTLZ-compressed file (lib/lzma.h) -> freshly allocated pages below 4 GiB; plain files are left as they are.
 * The packed buffer stays EfiLoaderData, i.e. reclaimable loader memory. */
static int unpack(void **buf, uint64_t *size, const CHAR16 *name)
{
    uint64_t un;
    if (!*buf || !ntlz_probe(*buf, *size, &un)) return 0;
    void *work = alloc_pages((NTLZ_WORK_SIZE + 4095) / 4096, EfiLoaderData, 0xFFFFFFFFull, 0);
    void *out = alloc_pages((un + 4095) / 4096 + 1, EfiLoaderData, 0xFFFFFFFFull, 0);
    if (!work || !out || ntlz_decode(*buf, *size, out, un, work)) {
        say(u"NTOS: cannot unpack "); say(name); say(u"\r\n");
        return -1;
    }
    BS->FreePages((EFI_PHYSICAL_ADDRESS)(uintptr_t)work, (NTLZ_WORK_SIZE + 4095) / 4096);
    *buf = out;
    *size = un;
    return 1;
}

static uint32_t ntos_type(uint32_t t)
{
    switch (t) {
    case EfiConventionalMemory: case EfiBootServicesCode: case EfiBootServicesData: return NTOS_MEM_USABLE;
    case EfiLoaderCode: case EfiLoaderData:  return NTOS_MEM_LOADER;
    case EfiACPIReclaimMemory:               return NTOS_MEM_ACPI_RECLAIM;
    case EfiACPIMemoryNVS:                   return NTOS_MEM_ACPI_NVS;
    case EfiUnusableMemory:                  return NTOS_MEM_BAD;
    default:                                 return NTOS_MEM_RESERVED;   /* runtime, MMIO, pal, persistent */
    }
}

static void fill_masks(struct ntos_framebuffer *fb, const EFI_GOP_MODE_INFO *i)
{
    fb->bpp = 32;
    if (i->PixelFormat == PixelRedGreenBlueReserved8BitPerColor) {
        fb->red_pos = 0; fb->green_pos = 8; fb->blue_pos = 16;
        fb->red_size = fb->green_size = fb->blue_size = 8;
    } else if (i->PixelFormat == PixelBlueGreenRedReserved8BitPerColor) {
        fb->blue_pos = 0; fb->green_pos = 8; fb->red_pos = 16;
        fb->red_size = fb->green_size = fb->blue_size = 8;
    } else {
        fb->red_pos   = (uint8_t)__builtin_ctz(i->RedMask);   fb->red_size   = (uint8_t)__builtin_popcount(i->RedMask);
        fb->green_pos = (uint8_t)__builtin_ctz(i->GreenMask); fb->green_size = (uint8_t)__builtin_popcount(i->GreenMask);
        fb->blue_pos  = (uint8_t)__builtin_ctz(i->BlueMask);  fb->blue_size  = (uint8_t)__builtin_popcount(i->BlueMask);
    }
}

static void setup_gop(struct ntos_framebuffer *fb)
{
    EFI_GOP *gop;
    memset(fb, 0, sizeof *fb);
    if (BS->LocateProtocol(&GOP_GUID, 0, (void **)&gop) || !gop || !gop->Mode) return;
    for (uint32_t m = 0; m < gop->Mode->MaxMode; m++) {
        EFI_GOP_MODE_INFO *i; UINTN sz;
        if (gop->QueryMode(gop, m, &sz, &i)) continue;
        if (i->HorizontalResolution == 1024 && i->VerticalResolution == 768 && i->PixelFormat != PixelBltOnly) {
            if (m == gop->Mode->Mode || gop->SetMode(gop, m) == EFI_SUCCESS) break;
        }
    }
    const EFI_GOP_MODE_INFO *i = gop->Mode->Info;
    if (!i || i->PixelFormat == PixelBltOnly || !gop->Mode->FrameBufferBase) return;
    fb->phys_addr = gop->Mode->FrameBufferBase;
    fb->width = i->HorizontalResolution; fb->height = i->VerticalResolution;
    fb->pitch = i->PixelsPerScanLine * 4;
    fill_masks(fb, i);
}

static uint64_t find_rsdp(void)
{
    uint64_t v1 = 0;
    for (UINTN i = 0; i < ST->NumberOfTableEntries; i++) {
        const EFI_CONFIGURATION_TABLE *t = &ST->ConfigurationTable[i];
        if (guid_eq(&t->VendorGuid, &ACPI2_GUID)) return (uint64_t)(uintptr_t)t->VendorTable;
        if (guid_eq(&t->VendorGuid, &ACPI1_GUID)) v1 = (uint64_t)(uintptr_t)t->VendorTable;
    }
    return v1;
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
    ST = st; BS = st->BootServices;
    dbg_init();
    dbg_puts("NTOS UEFI loader\n");
    BS->SetWatchdogTimer(0, 0, 0, 0);

    /* --- volume we were loaded from --- */
    EFI_LOADED_IMAGE *li; EFI_SIMPLE_FS *fs; EFI_FILE *root;
    if (BS->HandleProtocol(image, &IMG_GUID, (void **)&li) || BS->HandleProtocol(li->DeviceHandle, &SFS_GUID, (void **)&fs)
        || fs->OpenVolume(fs, &root)) {
        say(u"NTOS: cannot open boot volume\r\n"); BS->Stall(3000000); return EFI_LOAD_ERROR;
    }
    /* identity of the boot volume (BPB serial + label) so the kernel can find the same volume as a block device */
    uint32_t vol_serial = 0; char vol_label[11] = { 0 }; uint8_t part = 0xFE;
    {
        EFI_BLOCK_IO *bio;
        static uint8_t sec[4096] __attribute__((aligned(16)));
        if (BS->HandleProtocol(li->DeviceHandle, &BIO_GUID, (void **)&bio) == 0 && bio->Media && bio->Media->BlockSize >= 512
            && bio->Media->BlockSize <= sizeof sec && bio->ReadBlocks(bio, bio->Media->MediaId, 0, bio->Media->BlockSize, sec) == 0) {
            part = bio->Media->LogicalPartition ? 0xFE : 0xFF;
            if (sec[38] == 0x29) { memcpy(&vol_serial, sec + 39, 4); memcpy(vol_label, sec + 43, 11); }              /* FAT12/16 */
            else if (sec[66] == 0x29) { memcpy(&vol_serial, sec + 67, 4); memcpy(vol_label, sec + 71, 11); }         /* FAT32 */
        }
    }
    void *kfile = 0, *rd = 0; uint64_t ksize = 0, rdsize = 0;
    if (read_file(root, u"NTOS.SYS", &kfile, &ksize)) { say(u"NTOS: cannot read NTOS.SYS\r\n"); BS->Stall(3000000); return EFI_LOAD_ERROR; }
    if (read_file(root, u"RAMDISK.IMG", &rd, &rdsize)) { rd = 0; rdsize = 0; }
    if (unpack(&kfile, &ksize, u"NTOS.SYS") < 0 || unpack(&rd, &rdsize, u"RAMDISK.IMG") < 0) {
        BS->Stall(3000000); return EFI_LOAD_ERROR;
    }

    void *cmd = 0; uint64_t cmdsize = 0;
    if (read_file(root, u"CMDLINE.TXT", &cmd, &cmdsize) == EFI_SUCCESS && cmdsize < 1024) {
        ((char *)cmd)[cmdsize] = 0;                      /* read_file over-allocates a page */
    } else if (li->LoadOptionsSize >= 2 && li->LoadOptions) {
        cmd = alloc_pages(1, EfiLoaderData, 0xFFFFFFFFull, 0);     /* UCS-2 load options -> ASCII */
        if (cmd) {
            const CHAR16 *w = li->LoadOptions;
            uint32_t n = li->LoadOptionsSize / 2, i = 0;
            for (; i < n && i < 1000 && w[i]; i++) ((char *)cmd)[i] = (char)w[i];
            ((char *)cmd)[i] = 0;
            cmdsize = i;
        }
    } else {
        cmd = 0; cmdsize = 0;
    }

    struct kimg k;
    if (elf_probe(kfile, ksize, &k) < 0) { say(u"NTOS: bad kernel ELF\r\n"); BS->Stall(3000000); return EFI_LOAD_ERROR; }
    uint64_t kphys = KERNEL_PHYS;
    void *kdst = alloc_pages(k.span / 4096, EfiLoaderData, KERNEL_PHYS, 1);
    if (!kdst) {                                          /* 1 MiB busy: anywhere below 4 GiB */
        kdst = alloc_pages(k.span / 4096, EfiLoaderData, 0xFFFFFFFFull, 0);
        kphys = (uint64_t)(uintptr_t)kdst;
    }
    if (!kdst) { say(u"NTOS: no memory for kernel\r\n"); BS->Stall(3000000); return EFI_LOAD_ERROR; }
    elf_load(kfile, ksize, &k, kphys);

    struct ntos_bootinfo *bi = alloc_pages(1, EfiLoaderData, 0xFFFFFFFFull, 0);
    struct ntos_mem_region *mm = alloc_pages(MMAP_PAGES, EfiLoaderData, 0xFFFFFFFFull, 0);
    void *ptpool = alloc_pages(PT_PAGES, EfiLoaderData, 0xFFFFFFFFull, 0);
    void *stack = alloc_pages(STACK_PAGES, EfiLoaderData, 0xFFFFFFFFull, 0);
    EFI_MEMORY_DESCRIPTOR *emap = alloc_pages(EFIMAP_PAGES, EfiLoaderData, 0xFFFFFFFFull, 0);
    if (!bi || !mm || !ptpool || !stack || !emap) { say(u"NTOS: out of memory\r\n"); BS->Stall(3000000); return EFI_LOAD_ERROR; }
    memset(bi, 0, sizeof *bi);

    setup_gop(&bi->fb);
    bi->rsdp_addr = find_rsdp();

    /* --- final memory map + ExitBootServices (retry on stale key) --- */
    UINTN mapsz = 0, key = 0, dsz = 0; uint32_t dver = 0;
    EFI_STATUS s = EFI_LOAD_ERROR;
    for (int tries = 0; tries < 8; tries++) {
        mapsz = (UINTN)EFIMAP_PAGES * 4096;
        s = BS->GetMemoryMap(&mapsz, emap, &key, &dsz, &dver);
        if (s) break;
        s = BS->ExitBootServices(image, key);
        if (s == EFI_SUCCESS) break;
    }
    if (s) { dbg_puts("ExitBootServices failed\n"); return EFI_LOAD_ERROR; }
    /* ---- boot services are gone: no more firmware calls ---- */

    bm_reset();
    for (UINTN off = 0; off + dsz <= mapsz; off += dsz) {
        const EFI_MEMORY_DESCRIPTOR *d = (const EFI_MEMORY_DESCRIPTOR *)((const uint8_t *)emap + off);
        bm_add(d->PhysicalStart, d->NumberOfPages * 4096, ntos_type(d->Type));
    }
    bm_add(0, 0x1000, NTOS_MEM_RESERVED);
    bm_add(kphys, k.span, NTOS_MEM_KERNEL);
    bm_add((uint64_t)(uintptr_t)bi, 4096, NTOS_MEM_BOOTDATA);
    bm_add((uint64_t)(uintptr_t)mm, MMAP_PAGES * 4096ull, NTOS_MEM_BOOTDATA);
    if (rdsize) bm_add((uint64_t)(uintptr_t)rd, NTOS_ALIGN_UP(rdsize, 4096), NTOS_MEM_BOOTDATA);
    if (cmd && cmdsize) bm_add((uint64_t)(uintptr_t)cmd, 4096, NTOS_MEM_BOOTDATA);
    uint64_t fb_lo = 0, fb_hi = 0;
    if (bi->fb.phys_addr) {
        fb_lo = bi->fb.phys_addr; fb_hi = fb_lo + (uint64_t)bi->fb.pitch * bi->fb.height;
        bm_add(fb_lo, fb_hi - fb_lo, NTOS_MEM_FRAMEBUFFER);
    }
    uint32_t n = bm_normalize(mm, MMAP_PAGES * 4096 / sizeof(struct ntos_mem_region));
    if (!n) { dbg_puts("memory map overflow\n"); for (;;) __asm__ volatile("hlt"); }

    bi->magic = NTOS_BOOTINFO_MAGIC;
    bi->version = NTOS_BOOTINFO_VERSION;
    bi->boot_source = NTOS_BOOT_UEFI;
    bi->boot_media = NTOS_BOOTMEDIA_UEFI;
    bi->boot_part = part;
    bi->vol_serial = vol_serial;
    memcpy(bi->vol_label, vol_label, 11);
    bi->kernel_phys_base = kphys;
    bi->kernel_phys_size = k.span;
    bi->mmap_addr = (uint64_t)(uintptr_t)mm;
    bi->mmap_count = n;
    bi->ramdisk_addr = rdsize ? (uint64_t)(uintptr_t)rd : 0;
    bi->ramdisk_size = rdsize;
    bi->cmdline_addr = (cmd && cmdsize) ? (uint64_t)(uintptr_t)cmd : 0;

    struct ptctx pc;
    pt_init(&pc, ptpool, PT_PAGES);
    if (pt_build(&pc, &k, kphys, fb_lo, fb_hi,
                 (uint64_t)(uintptr_t)li->ImageBase, (uint64_t)(uintptr_t)li->ImageBase + li->ImageSize)) {
        dbg_puts("page table pool exhausted\n"); for (;;) __asm__ volatile("hlt");
    }
    dbg_puts("NTOS UEFI: jumping to kernel\n");
    boot_jump((uint64_t)(uintptr_t)pc.pml4, k.entry, bi, (uint64_t)(uintptr_t)stack + STACK_PAGES * 4096ull);
}
